#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <dbt.h>
#include <initguid.h>
#include "state.h"
#include "i18n.h"
#include "providers/device_manager.h"
#include "tray_icon.h"
#include "flyout.h"
#include "settings_wnd.h"
#include <cstdio>
#include <cwchar>
#include <algorithm>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")

// Device interface GUIDs for instant WM_DEVICECHANGE notifications
DEFINE_GUID(GUID_DEVINTERFACE_HID_LOCAL,
    0x4D1E55B2, 0xF16F, 0x11CF, 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30);
DEFINE_GUID(GUID_BTHPORT_DEVICE_INTERFACE_LOCAL,
    0x0850302A, 0xB344, 0x4FDA, 0x9B, 0xE9, 0x90, 0x57, 0x6B, 0x8D, 0x46, 0xF0);

namespace {

constexpr UINT WM_TRAY_CALLBACK      = WM_APP + 1;
constexpr UINT WM_APP_OPEN_SETTINGS_NA = WM_APP + 21; // wParam = initialX, lParam = initialY (no-activate)
constexpr UINT WM_APP_FLYOUT_NA        = WM_APP + 22; // wParam = 1 (show no-activate) or 0 (hide), lParam = packed (x,y) or 0
constexpr UINT WM_APP_SET_LANG_NA      = WM_APP + 23; // wParam = 0 ("auto") or 1..13 (kLanguages[wParam - 1])

constexpr UINT TRAY_UID_PRIMARY      = 1; // Mouse (Dual mode) or Unified icon (Single modes)
constexpr UINT TRAY_UID_SECONDARY    = 2; // Headphones (Dual mode)

constexpr UINT_PTR TIMER_PERIODIC     = 1;
constexpr UINT_PTR TIMER_HW_DEBOUNCE  = 2;
constexpr UINT_PTR TIMER_MOUSE_WAKE   = 3;
constexpr UINT_PTR TIMER_STARTUP_TRIM = 4;
constexpr UINT_PTR TIMER_BT_GRACE     = 5;

double GetUserIdleSeconds() {
    LASTINPUTINFO lii = {};
    lii.cbSize = sizeof(lii);
    if (GetLastInputInfo(&lii)) {
        DWORD elapsed = GetTickCount() - lii.dwTime;
        return elapsed / 1000.0;
    }
    return 9999.0;
}

enum MenuCmd : UINT {
    IDM_OPEN_FLYOUT     = 1001,
    IDM_REFRESH_NOW     = 1002,
    IDM_TOGGLE_PIN      = 1003,
    IDM_LAYER_TOPMOST   = 1004,
    IDM_LAYER_BOTTOM    = 1005,
    IDM_MODE_DUAL       = 1006,
    IDM_MODE_SINGLE     = 1007,
    IDM_MODE_SINGLE_NUM = 1008,
    IDM_TOGGLE_STARTUP  = 1009,
    IDM_OPEN_SETTINGS   = 1010,
    IDM_EXIT            = 1011
};

constexpr const wchar_t* kHostWndClass = L"BatteryTrayNativeHostWnd";

class BatteryTrayApp {
public:
    BatteryTrayApp() = default;
    ~BatteryTrayApp() = default;

    bool Init(HINSTANCE hInst, UINT showExistingMsg) {
        hinst_ = hInst;
        msg_show_existing_ = showExistingMsg;
        msg_taskbar_created_ = RegisterWindowMessageW(L"TaskbarCreated");

        cfg_ = LoadPersistedConfig();
        i18n::SetLanguageCode(cfg_.language);
        MigratePythonStartupIfPresent();

        // Seed initial snapshot with persisted cached percentages (in dimmed gray until live read completes)
        snap_.mouse.pct = cfg_.last_mouse_pct;
        snap_.mouse.voltage_mv = cfg_.last_mouse_mv;
        snap_.mouse.live = false;
        if (cfg_.last_mouse_name[0] != L'\0') {
            wcscpy_s(snap_.mouse_name, cfg_.last_mouse_name);
        }
        snap_.left_bud.pct = cfg_.last_left_pct;
        snap_.left_bud.live = false;
        snap_.right_bud.pct = cfg_.last_right_pct;
        snap_.right_bud.live = false;
        snap_.case_box.pct = cfg_.last_case_pct;
        snap_.case_box.live = false;
        if (cfg_.last_bt_name[0] != L'\0') {
            wcscpy_s(snap_.bt_name, cfg_.last_bt_name);
        }

        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &BatteryTrayApp::WndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = kHostWndClass;
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(0, kHostWndClass, L"BatteryTrayNativeHost", WS_OVERLAPPEDWINDOW,
            0, 0, 0, 0, nullptr, nullptr, hInst, this);
        if (!hwnd_) return false;

        ApplyDarkThemeToWindow(hwnd_, true);

        if (!flyout_.Initialize(hInst, hwnd_)) return false;
        flyout_.SetWidgetConfig(cfg_.widget_pinned, cfg_.widget_behind_windows, cfg_.widget_x, cfg_.widget_y);
        flyout_.SetOpacityPct(cfg_.flyout_opacity_pct);
        flyout_.SetHiddenDevices(cfg_.hidden_devices);

        RegisterHardwareHooks();
        AddOrUpdateTrayIcons(true);

        // Start unified modular DeviceManager (single 64KB worker; AdvancedTwsBle stays dormant when 0)
        device_mgr_.Start(hwnd_, cfg_);

        // Periodic lightweight poll timer (default 150s = 2.5 minutes)
        SetTimer(hwnd_, TIMER_PERIODIC, (UINT)(cfg_.poll_interval_sec * 1000), nullptr);

        // One-shot working set trim ~2s after startup once initial hardware polls & tray icons complete
        SetTimer(hwnd_, TIMER_STARTUP_TRIM, 2000, nullptr);

        if (cfg_.widget_pinned) {
            flyout_.ShowPinnedAtSavedOrDefault(snap_);
        }

        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
        return true;
    }

    int Run() {
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Cleanup();
        return (int)msg.wParam;
    }

private:
    UINT GetTaskbarDpi() const {
        HWND hTray = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (hTray) {
            UINT d = GetDpiForWindow(hTray);
            if (d > 0) return d;
        }
        UINT d = GetDpiForSystem();
        return (d > 0) ? d : 96;
    }

    void Cleanup() {
        KillTimer(hwnd_, TIMER_PERIODIC);
        KillTimer(hwnd_, TIMER_HW_DEBOUNCE);
        KillTimer(hwnd_, TIMER_MOUSE_WAKE);
        KillTimer(hwnd_, TIMER_STARTUP_TRIM);
        KillTimer(hwnd_, TIMER_BT_GRACE);

        if (hdev_notify_hid_) { UnregisterDeviceNotification(hdev_notify_hid_); hdev_notify_hid_ = nullptr; }
        if (hdev_notify_bth_) { UnregisterDeviceNotification(hdev_notify_bth_); hdev_notify_bth_ = nullptr; }

        device_mgr_.Stop();
        settings_wnd_.Close();
        flyout_.Shutdown();
        RemoveTrayIcons();
        ShutdownTrayIconResources();
        SaveCacheToDisk();

        if (hwnd_) {
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
    }

    void RegisterHardwareHooks() {
        DEV_BROADCAST_DEVICEINTERFACE_W dbiHid = {};
        dbiHid.dbcc_size = sizeof(dbiHid);
        dbiHid.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
        dbiHid.dbcc_classguid = GUID_DEVINTERFACE_HID_LOCAL;
        hdev_notify_hid_ = RegisterDeviceNotificationW(hwnd_, &dbiHid, DEVICE_NOTIFY_WINDOW_HANDLE);

        DEV_BROADCAST_DEVICEINTERFACE_W dbiBth = {};
        dbiBth.dbcc_size = sizeof(dbiBth);
        dbiBth.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
        dbiBth.dbcc_classguid = GUID_BTHPORT_DEVICE_INTERFACE_LOCAL;
        hdev_notify_bth_ = RegisterDeviceNotificationW(hwnd_, &dbiBth, DEVICE_NOTIFY_WINDOW_HANDLE);
    }

    void WakeMousePoller() {
        device_mgr_.RequestPoll();
    }

    void RefreshAllNow() {
        sleep_backoff_sec_ = 10.0;
        device_mgr_.RequestPoll();
    }

    void SaveCacheToDisk() {
        bool dirty = false;
        if (snap_.mouse.pct >= 1 && snap_.mouse.pct != cfg_.last_mouse_pct) {
            cfg_.last_mouse_pct = snap_.mouse.pct; dirty = true;
        }
        if (snap_.mouse.voltage_mv >= 2500 && snap_.mouse.voltage_mv != cfg_.last_mouse_mv) {
            cfg_.last_mouse_mv = snap_.mouse.voltage_mv; dirty = true;
        }
        if (snap_.mouse_name[0] != L'\0' && wcscmp(snap_.mouse_name, cfg_.last_mouse_name) != 0) {
            wcscpy_s(cfg_.last_mouse_name, snap_.mouse_name); dirty = true;
        }
        if (snap_.left_bud.pct >= 1 && snap_.left_bud.pct != cfg_.last_left_pct) {
            cfg_.last_left_pct = snap_.left_bud.pct; dirty = true;
        }
        if (snap_.right_bud.pct >= 1 && snap_.right_bud.pct != cfg_.last_right_pct) {
            cfg_.last_right_pct = snap_.right_bud.pct; dirty = true;
        }
        if (snap_.case_box.pct >= 1 && snap_.case_box.pct != cfg_.last_case_pct) {
            cfg_.last_case_pct = snap_.case_box.pct; dirty = true;
        }
        if (snap_.bt_name[0] != L'\0' && wcscmp(snap_.bt_name, cfg_.last_bt_name) != 0) {
            wcscpy_s(cfg_.last_bt_name, snap_.bt_name); dirty = true;
        }
        uint64_t mac = device_mgr_.GetDiscoveredBtMac();
        if (mac != 0 && mac != cfg_.bt_mac_addr) {
            cfg_.bt_mac_addr = mac; dirty = true;
        }
        if (dirty) SavePersistedConfig(cfg_);
    }

    struct TrayLogicalDevice {
        std::wstring name;
        DeviceCategory category = DeviceCategory::Other;
        int pct = -1;
        bool live = false;
        bool charging = false;
        bool wired = false;
        bool sleeping = false;
        bool connected = false;
        int voltageMv = 0;

        bool isTwsGroup = false;
        bool hasLeft = false;
        int leftPct = -1;
        bool leftChg = false;
        bool hasRight = false;
        int rightPct = -1;
        bool rightChg = false;
        bool hasCase = false;
        int casePct = -1;
        bool caseChg = false;

        ItemVisualState VisualState() const {
            if (pct < 0 || pct > 100) return ItemVisualState::Unknown;
            if (!live) return ItemVisualState::Cached;
            if (charging) return ItemVisualState::Charging;
            return ItemVisualState::Active;
        }
    };

    std::vector<TrayLogicalDevice> BuildTrayLogicalDevices() const {
        std::vector<TrayLogicalDevice> out;
        std::map<std::wstring, size_t> twsGroupIndex;

        for (const auto& d : snap_.devices) {
            if (!cfg_.IsDeviceVisible(d.id)) continue;

            if (d.isTwsChild) {
                wchar_t keyBuf[64];
                if (d.btAddress != 0) {
                    swprintf_s(keyBuf, L"mac:%012llx", static_cast<unsigned long long>(d.btAddress));
                } else {
                    wcsncpy_s(keyBuf, d.name.c_str(), _TRUNCATE);
                }
                std::wstring groupKey(keyBuf);

                auto it = twsGroupIndex.find(groupKey);
                size_t idx = 0;
                if (it == twsGroupIndex.end()) {
                    TrayLogicalDevice grp;
                    grp.name = d.name.empty() ? d.EffectiveName() : d.name;
                    grp.category = DeviceCategory::Earbuds;
                    grp.isTwsGroup = true;
                    idx = out.size();
                    out.push_back(std::move(grp));
                    twsGroupIndex[groupKey] = idx;
                } else {
                    idx = it->second;
                }

                auto& grp = out[idx];
                grp.connected = grp.connected || d.connected;
                if (d.twsRole == L'L') {
                    grp.hasLeft = true;
                    grp.leftPct = d.percent;
                    grp.leftChg = d.isCharging;
                } else if (d.twsRole == L'R') {
                    grp.hasRight = true;
                    grp.rightPct = d.percent;
                    grp.rightChg = d.isCharging;
                } else if (d.twsRole == L'C') {
                    grp.hasCase = true;
                    grp.casePct = d.percent;
                    grp.caseChg = d.isCharging;
                }

                // Summarize L/R (or Case if only Case is visible)
                if (d.twsRole == L'L' || d.twsRole == L'R') {
                    if (d.live && d.percent >= 0) {
                        if (!grp.live || grp.pct < 0 || d.percent < grp.pct) {
                            grp.pct = d.percent;
                        }
                        grp.live = true;
                        if (d.isCharging) grp.charging = true;
                    } else if (!grp.live && d.percent >= 0) {
                        if (grp.pct < 0 || d.percent < grp.pct) grp.pct = d.percent;
                    }
                } else if (d.twsRole == L'C' && !grp.hasLeft && !grp.hasRight) {
                    if (d.percent >= 0) {
                        grp.pct = d.percent;
                        grp.live = d.live;
                        grp.charging = d.isCharging;
                    }
                }
            } else {
                TrayLogicalDevice item;
                item.name = d.EffectiveName();
                if (item.name.empty()) item.name = i18n::Tr(i18n::StrId::GenericDevice);
                item.category = d.category;
                item.pct = d.percent;
                item.live = d.live;
                item.charging = d.isCharging;
                item.wired = d.wired;
                item.sleeping = d.sleeping;
                item.connected = d.connected;
                item.voltageMv = d.voltageMv;
                out.push_back(std::move(item));
            }
        }
        return out;
    }

    static std::wstring FormatOneLineSummary(const TrayLogicalDevice& d) {
        wchar_t line[128] = {};
        if (d.isTwsGroup) {
            std::wstring parts;
            auto addPart = [&](const wchar_t* tag, bool has, int pct, bool chg) {
                if (!has) return;
                if (!parts.empty()) parts += L" · ";
                wchar_t b[24];
                if (pct >= 0) swprintf_s(b, L"%ls:%d%%%ls", tag, pct, chg ? L"⚡" : L"");
                else swprintf_s(b, L"%ls:--", tag);
                parts += b;
            };
            addPart(L"L", d.hasLeft, d.leftPct, d.leftChg);
            addPart(L"R", d.hasRight, d.rightPct, d.rightChg);
            addPart(i18n::Tr(i18n::StrId::TwsCaseShort), d.hasCase, d.casePct, d.caseChg);
            swprintf_s(line, L"%ls: %ls", d.name.c_str(), parts.c_str());
            return line;
        }
        if (d.pct >= 0) {
            if (d.charging) {
                swprintf_s(line, L"%ls: %d%%⚡", d.name.c_str(), d.pct);
            } else if (d.sleeping) {
                swprintf_s(line, L"%ls: %d%% (%ls)", d.name.c_str(), d.pct, i18n::Tr(i18n::StrId::StatusSleepShort));
            } else {
                swprintf_s(line, L"%ls: %d%%", d.name.c_str(), d.pct);
            }
        } else {
            swprintf_s(line, L"%ls: --", d.name.c_str());
        }
        return line;
    }

    void FormatSingleDeviceTooltip(const TrayLogicalDevice& d, wchar_t (&tip)[128]) const {
        if (d.isTwsGroup) {
            std::wstring parts;
            auto addPart = [&](const wchar_t* tag, bool has, int pct, bool chg) {
                if (!has) return;
                if (!parts.empty()) parts += L" · ";
                wchar_t b[32];
                if (pct >= 0) swprintf_s(b, L"%ls: %d%%%ls", tag, pct, chg ? L"⚡" : L"");
                else swprintf_s(b, L"%ls: --", tag);
                parts += b;
            };
            addPart(L"L", d.hasLeft, d.leftPct, d.leftChg);
            addPart(L"R", d.hasRight, d.rightPct, d.rightChg);
            addPart(i18n::Tr(i18n::StrId::TwsCaseShort), d.hasCase, d.casePct, d.caseChg);
            swprintf_s(tip, L"%ls (%ls)\n%ls",
                d.name.c_str(),
                d.connected ? i18n::Tr(i18n::StrId::StatusConnected) : i18n::Tr(i18n::StrId::StatusDisconnected),
                parts.c_str());
            return;
        }

        if (d.live && d.pct >= 0) {
            wchar_t valLine[64] = {};
            if (d.voltageMv > 0) {
                const wchar_t* mode = d.charging ? i18n::Tr(i18n::StrId::StatusCharging)
                                                 : (d.wired ? i18n::Tr(i18n::StrId::StatusUsb) : i18n::Tr(i18n::StrId::StatusActive));
                swprintf_s(valLine, i18n::Tr(i18n::StrId::TipBatteryVoltFmt), d.pct, d.voltageMv / 1000.0);
                swprintf_s(tip, L"%ls (%ls)\n%ls", d.name.c_str(), mode, valLine);
            } else {
                const wchar_t* mode = d.charging ? i18n::Tr(i18n::StrId::StatusCharging)
                                                 : (d.wired ? i18n::Tr(i18n::StrId::StatusUsb) : i18n::Tr(i18n::StrId::StatusConnected));
                swprintf_s(valLine, i18n::Tr(i18n::StrId::TipBatteryFmt), d.pct);
                swprintf_s(tip, L"%ls (%ls)\n%ls", d.name.c_str(), mode, valLine);
            }
        } else if (d.sleeping) {
            if (d.pct >= 0) {
                wchar_t valLine[64] = {};
                swprintf_s(valLine, i18n::Tr(i18n::StrId::TipLastValueFmt), d.pct);
                swprintf_s(tip, L"%ls (%ls)\n%ls", d.name.c_str(), i18n::Tr(i18n::StrId::StatusSleep), valLine);
            } else {
                swprintf_s(tip, L"%ls (%ls)", d.name.c_str(), i18n::Tr(i18n::StrId::StatusSleep));
            }
        } else if (d.pct >= 0) {
            wchar_t valLine[64] = {};
            swprintf_s(valLine, i18n::Tr(i18n::StrId::TipLastValueFmt), d.pct);
            swprintf_s(tip, L"%ls (%ls)\n%ls",
                d.name.c_str(),
                d.connected ? i18n::Tr(i18n::StrId::StatusConnected) : i18n::Tr(i18n::StrId::StatusDisconnected),
                valLine);
        } else {
            swprintf_s(tip, L"%ls (%ls)",
                d.name.c_str(),
                d.connected ? i18n::Tr(i18n::StrId::StatusConnected) : i18n::Tr(i18n::StrId::StatusDisconnected));
        }
    }

    void FormatUnifiedTooltip(const std::vector<TrayLogicalDevice>& logical, wchar_t (&tip)[128]) const {
        if (logical.empty()) {
            const wchar_t* msg = !snap_.devices.empty()
                ? i18n::Tr(i18n::StrId::EmptyHidden)
                : i18n::Tr(i18n::StrId::EmptyNoDevices);
            swprintf_s(tip, L"BatteryTray\n%ls", msg);
            return;
        }
        if (logical.size() == 1) {
            FormatSingleDeviceTooltip(logical[0], tip);
            return;
        }

        std::wstring acc;
        for (size_t i = 0; i < logical.size(); ++i) {
            std::wstring line = FormatOneLineSummary(logical[i]);
            std::wstring next = acc.empty() ? line : (acc + L"\n" + line);
            if (next.size() >= 122) {
                if (i < logical.size()) {
                    wchar_t moreBody[32];
                    swprintf_s(moreBody, i18n::Tr(i18n::StrId::TipMoreFmt), logical.size() - i);
                    std::wstring more = std::wstring(L"\n") + moreBody;
                    if (acc.size() + more.size() < 127) acc += more;
                }
                break;
            }
            acc = std::move(next);
        }
        wcsncpy_s(tip, acc.c_str(), _TRUNCATE);
    }

    void AddOrUpdateTrayIcons(bool forceRecreate = false) {
        if (forceRecreate) {
            primary_added_ = false;
            secondary_added_ = false;
        }

        bool lightTaskbar = IsSystemLightTheme(true);
        UINT dpi = GetTaskbarDpi();
        auto logical = BuildTrayLogicalDevices();

        bool showPrimaryIcon = true;
        bool showSecondaryIcon = (cfg_.icon_mode == IconMode::DualNumeric && logical.size() >= 2);

        // 1. Primary icon (Unified in Single modes, or logical[0] in DualNumeric)
        if (showPrimaryIcon) {
            HICON hNewPrimary = nullptr;
            wchar_t tip1[128] = {};

            if (cfg_.icon_mode == IconMode::SingleMinimal) {
                int worstLive = 999;
                int worstCached = 999;
                bool anyLive = false;
                bool anyChg = false;

                for (const auto& d : logical) {
                    if (d.live && d.pct >= 0) {
                        anyLive = true;
                        worstLive = std::min(worstLive, d.pct);
                        if (d.charging) anyChg = true;
                    } else if (d.pct >= 0) {
                        worstCached = std::min(worstCached, d.pct);
                    }
                }

                int pctToDraw = anyLive ? worstLive : ((worstCached <= 100) ? worstCached : -1);
                hNewPrimary = RenderMinimalistTrayIcon(pctToDraw, anyLive, anyChg, lightTaskbar, dpi);
                FormatUnifiedTooltip(logical, tip1);
            } else if (cfg_.icon_mode == IconMode::SingleNumeric) {
                const TrayLogicalDevice* chosen = nullptr;
                for (const auto& d : logical) {
                    if (!chosen) {
                        chosen = &d;
                        continue;
                    }
                    bool dLive = d.live && d.pct >= 0;
                    bool cLive = chosen->live && chosen->pct >= 0;
                    if (dLive && !cLive) {
                        chosen = &d;
                    } else if (dLive == cLive) {
                        if (d.pct >= 0 && (chosen->pct < 0 || d.pct < chosen->pct)) {
                            chosen = &d;
                        }
                    }
                }

                if (chosen) {
                    TrayDeviceKind kind = (chosen->category == DeviceCategory::Headphones || chosen->category == DeviceCategory::Earbuds)
                        ? TrayDeviceKind::Headphones : TrayDeviceKind::Mouse;
                    hNewPrimary = RenderNumericTrayIcon(kind, chosen->pct, chosen->VisualState(), lightTaskbar, dpi);
                } else {
                    hNewPrimary = RenderMinimalistTrayIcon(-1, false, false, lightTaskbar, dpi);
                }
                FormatUnifiedTooltip(logical, tip1);
            } else {
                // DualNumeric mode
                if (logical.empty()) {
                    hNewPrimary = RenderMinimalistTrayIcon(-1, false, false, lightTaskbar, dpi);
                    FormatUnifiedTooltip(logical, tip1);
                } else {
                    const auto& d0 = logical[0];
                    TrayDeviceKind kind0 = (d0.category == DeviceCategory::Headphones || d0.category == DeviceCategory::Earbuds)
                        ? TrayDeviceKind::Headphones : TrayDeviceKind::Mouse;
                    hNewPrimary = RenderNumericTrayIcon(kind0, d0.pct, d0.VisualState(), lightTaskbar, dpi);
                    FormatSingleDeviceTooltip(d0, tip1);
                }
            }

            NOTIFYICONDATAW nid1 = {};
            nid1.cbSize = sizeof(nid1);
            nid1.hWnd = hwnd_;
            nid1.uID = TRAY_UID_PRIMARY;
            nid1.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
            nid1.uCallbackMessage = WM_TRAY_CALLBACK;
            nid1.hIcon = hNewPrimary;
            wcsncpy_s(nid1.szTip, tip1, _TRUNCATE);

            if (!primary_added_) {
                primary_added_ = (Shell_NotifyIconW(NIM_ADD, &nid1) != FALSE);
            } else {
                Shell_NotifyIconW(NIM_MODIFY, &nid1);
            }
            if (icon_primary_) DestroyIcon(icon_primary_);
            icon_primary_ = hNewPrimary;
        }

        // 2. Secondary icon (logical[1] in DualNumeric when >= 2 visible logical devices)
        if (showSecondaryIcon) {
            const auto& d1 = logical[1];
            TrayDeviceKind kind1 = (d1.category == DeviceCategory::Headphones || d1.category == DeviceCategory::Earbuds)
                ? TrayDeviceKind::Headphones : TrayDeviceKind::Mouse;
            HICON hNewSecondary = RenderNumericTrayIcon(kind1, d1.pct, d1.VisualState(), lightTaskbar, dpi);

            NOTIFYICONDATAW nid2 = {};
            nid2.cbSize = sizeof(nid2);
            nid2.hWnd = hwnd_;
            nid2.uID = TRAY_UID_SECONDARY;
            nid2.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
            nid2.uCallbackMessage = WM_TRAY_CALLBACK;
            nid2.hIcon = hNewSecondary;
            FormatSingleDeviceTooltip(d1, nid2.szTip);

            if (!secondary_added_) {
                secondary_added_ = (Shell_NotifyIconW(NIM_ADD, &nid2) != FALSE);
            } else {
                Shell_NotifyIconW(NIM_MODIFY, &nid2);
            }
            if (icon_secondary_) DestroyIcon(icon_secondary_);
            icon_secondary_ = hNewSecondary;
        } else {
            if (secondary_added_) {
                NOTIFYICONDATAW nid2 = {};
                nid2.cbSize = sizeof(nid2);
                nid2.hWnd = hwnd_;
                nid2.uID = TRAY_UID_SECONDARY;
                Shell_NotifyIconW(NIM_DELETE, &nid2);
                secondary_added_ = false;
            }
            if (icon_secondary_) {
                DestroyIcon(icon_secondary_);
                icon_secondary_ = nullptr;
            }
        }
    }

    void RemoveTrayIcons() {
        if (primary_added_) {
            NOTIFYICONDATAW nid = {};
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd_;
            nid.uID = TRAY_UID_PRIMARY;
            Shell_NotifyIconW(NIM_DELETE, &nid);
            primary_added_ = false;
        }
        if (secondary_added_) {
            NOTIFYICONDATAW nid = {};
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd_;
            nid.uID = TRAY_UID_SECONDARY;
            Shell_NotifyIconW(NIM_DELETE, &nid);
            secondary_added_ = false;
        }
        if (icon_primary_)   { DestroyIcon(icon_primary_);   icon_primary_ = nullptr; }
        if (icon_secondary_) { DestroyIcon(icon_secondary_); icon_secondary_ = nullptr; }
    }

    void SendNativeToast(const wchar_t* title, const wchar_t* body, DWORD infoFlags) {
        UINT targetUid = primary_added_ ? TRAY_UID_PRIMARY : (secondary_added_ ? TRAY_UID_SECONDARY : 0);
        if (targetUid == 0) return;

        NOTIFYICONDATAW nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = targetUid;
        nid.uFlags = NIF_INFO;
        nid.dwInfoFlags = infoFlags;
        wcsncpy_s(nid.szInfoTitle, title, _TRUNCATE);
        wcsncpy_s(nid.szInfo, body, _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    void CheckLowAndFullBatteryAlerts() {
        for (const auto& d : snap_.devices) {
            if (!cfg_.IsDeviceVisible(d.id)) continue;

            std::wstring label = d.EffectiveName();
            if (d.isTwsChild) {
                if (d.twsRole == L'L')      label += std::wstring(L" (") + i18n::Tr(i18n::StrId::TwsLeft) + L")";
                else if (d.twsRole == L'R') label += std::wstring(L" (") + i18n::Tr(i18n::StrId::TwsRight) + L")";
                else if (d.twsRole == L'C') label += std::wstring(L" (") + i18n::Tr(i18n::StrId::TwsCase) + L")";
            }

            bool& warnedLow = warned_low_by_id_[d.id];
            if (d.live && !d.isCharging && d.percent >= 1 && d.percent < 15) {
                if (!warnedLow) {
                    warnedLow = true;
                    wchar_t msg[192];
                    swprintf_s(msg, i18n::Tr(i18n::StrId::ToastLowBodyFmt), label.c_str(), d.percent);
                    SendNativeToast(i18n::Tr(i18n::StrId::ToastLowTitle), msg, NIIF_WARNING);
                }
            } else if (d.isCharging || (d.live && d.percent >= 20)) {
                warnedLow = false;
            }

            bool& sawChg = saw_charging_by_id_[d.id];
            bool& notifiedFull = notified_full_by_id_[d.id];
            if (d.live && (d.isCharging || d.wired) && d.percent >= 1 && d.percent < 100) {
                sawChg = true;
            }
            if (d.live && d.percent >= 100 && (d.isCharging || (d.wired && sawChg))) {
                if (!notifiedFull) {
                    notifiedFull = true;
                    wchar_t msg[192];
                    swprintf_s(msg, i18n::Tr(i18n::StrId::ToastFullBodyFmt), label.c_str());
                    SendNativeToast(i18n::Tr(i18n::StrId::ToastFullTitle), msg, NIIF_INFO);
                }
            } else if (!d.isCharging && !d.wired) {
                notifiedFull = false;
                sawChg = false;
            } else if (d.live && d.percent <= 97) {
                notifiedFull = false;
            }
        }
    }

    RECT GetTrayIconAnchorRect(UINT trayUid) const {
        if (trayUid == TRAY_UID_PRIMARY && !primary_added_ && secondary_added_) {
            trayUid = TRAY_UID_SECONDARY;
        }
        NOTIFYICONIDENTIFIER niid = {};
        niid.cbSize = sizeof(niid);
        niid.hWnd = hwnd_;
        niid.uID = trayUid;
        RECT rc = {};
        if (FAILED(Shell_NotifyIconGetRect(&niid, &rc))) {
            POINT pt = {};
            GetCursorPos(&pt);
            rc = { pt.x - 8, pt.y - 8, pt.x + 8, pt.y + 8 };
        }
        return rc;
    }

    void SyncSettingsWindowIfOpen() {
        if (settings_wnd_.IsOpen()) {
            settings_wnd_.UpdateState(cfg_, snap_, IsStartupEnabled());
        }
    }

    void OpenSettingsWindow(bool activate = true, int initialX = kWidgetPosUnset, int initialY = kWidgetPosUnset) {
        SettingsCallbacks cb = {};
        cb.ctx = this;
        cb.onConfigChanged = &BatteryTrayApp::OnSettingsConfigChangedStatic;
        cb.onDeviceVisibilityToggled = &BatteryTrayApp::OnSettingsDeviceVisibilityStatic;
        cb.onDeviceAliasChanged = &BatteryTrayApp::OnSettingsDeviceAliasStatic;
        cb.onStartupToggled = &BatteryTrayApp::OnSettingsStartupToggledStatic;
        cb.onDeactivated = &BatteryTrayApp::OnSettingsDeactivatedStatic;
        cb.onClosed = &BatteryTrayApp::OnSettingsClosedStatic;
        settings_wnd_.Open(hinst_, hwnd_, cfg_, snap_, IsStartupEnabled(), cb, activate, initialX, initialY);
    }

    static void OnSettingsConfigChangedStatic(void* ctx, const PersistedConfig& newCfg, bool saveToDisk, bool previewFlyout) {
        static_cast<BatteryTrayApp*>(ctx)->OnSettingsConfigChanged(newCfg, saveToDisk, previewFlyout);
    }

    static void OnSettingsDeviceVisibilityStatic(void* ctx, const std::wstring& deviceId, bool visible) {
        static_cast<BatteryTrayApp*>(ctx)->OnSettingsDeviceVisibilityChanged(deviceId, visible);
    }

    static void OnSettingsDeviceAliasStatic(void* ctx, const std::wstring& deviceId, const std::wstring& newAlias) {
        static_cast<BatteryTrayApp*>(ctx)->OnSettingsDeviceAliasChanged(deviceId, newAlias);
    }

    static void OnSettingsStartupToggledStatic(void* ctx, bool enabled) {
        static_cast<BatteryTrayApp*>(ctx)->OnSettingsStartupToggled(enabled);
    }

    static void OnSettingsDeactivatedStatic(void* ctx, HWND newActiveHwnd) {
        static_cast<BatteryTrayApp*>(ctx)->OnSettingsDeactivated(newActiveHwnd);
    }

    static void OnSettingsClosedStatic(void* ctx) {
        static_cast<BatteryTrayApp*>(ctx)->OnSettingsClosed();
    }

    void OnSettingsConfigChanged(const PersistedConfig& newCfg, bool saveToDisk, bool previewFlyout) {
        bool trayDirty = (cfg_.icon_mode != newCfg.icon_mode);
        bool twsChanged = (cfg_.advanced_tws_ble != newCfg.advanced_tws_ble);
        bool langChanged = (_wcsicmp(cfg_.language, newCfg.language) != 0);

        cfg_.icon_mode          = newCfg.icon_mode;
        cfg_.flyout_opacity_pct = newCfg.flyout_opacity_pct;
        cfg_.advanced_tws_ble   = newCfg.advanced_tws_ble;
        wcsncpy_s(cfg_.language, newCfg.language, _TRUNCATE);

        if (langChanged) {
            i18n::SetLanguageCode(cfg_.language);
            trayDirty = true;
        }

        flyout_.SetOpacityPct(cfg_.flyout_opacity_pct);
        if (langChanged) {
            flyout_.RefreshAppearance();
        }

        if (previewFlyout && !flyout_.IsVisible()) {
            flyout_.ShowPreviewNoActivate(GetTrayIconAnchorRect(TRAY_UID_PRIMARY), snap_);
        }

        if (trayDirty) {
            AddOrUpdateTrayIcons(false);
        }

        if (saveToDisk) {
            SavePersistedConfig(cfg_);
        }

        if (twsChanged) {
            device_mgr_.SetAdvancedTwsEnabled(cfg_.advanced_tws_ble, cfg_);
            if (!cfg_.advanced_tws_ble) {
                SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
            }
        }
    }

    void OnSettingsDeviceVisibilityChanged(const std::wstring& deviceId, bool visible) {
        if (visible) {
            cfg_.hidden_devices.erase(deviceId);
            SaveIniSectionValue(L"HiddenDevices", deviceId, L"");
        } else {
            cfg_.hidden_devices[deviceId] = true;
            SaveIniSectionValue(L"HiddenDevices", deviceId, L"1");
        }

        flyout_.SetHiddenDevices(cfg_.hidden_devices);
        if (flyout_.IsVisible()) {
            flyout_.UpdateSnapshot(snap_);
        }
        AddOrUpdateTrayIcons(false);
    }

    void OnSettingsDeviceAliasChanged(const std::wstring& deviceId, const std::wstring& newAlias) {
        device_mgr_.SetDeviceAlias(deviceId, newAlias);
        device_mgr_.FillSnapshot(snap_, cfg_);
        AddOrUpdateTrayIcons(false);
        flyout_.UpdateSnapshot(snap_);
        SyncSettingsWindowIfOpen();
    }

    void OnSettingsStartupToggled(bool enabled) {
        SetStartupEnabled(enabled);
    }

    void OnSettingsDeactivated(HWND newActiveHwnd) {
        if (!cfg_.widget_pinned && flyout_.IsVisible()) {
            if (newActiveHwnd != flyout_.GetHwnd()) {
                flyout_.Hide();
            }
        }
    }

    void OnSettingsClosed() {
        if (flyout_.IsVisible() && !cfg_.widget_pinned) {
            flyout_.Hide();
        }
        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
    }

    void TogglePinMode() {
        cfg_.widget_pinned = !cfg_.widget_pinned;
        SavePersistedConfig(cfg_);
        flyout_.SetWidgetConfig(cfg_.widget_pinned, cfg_.widget_behind_windows, cfg_.widget_x, cfg_.widget_y);
        if (cfg_.widget_pinned && !flyout_.IsVisible()) {
            flyout_.ShowPinnedAtSavedOrDefault(snap_);
        }
        SyncSettingsWindowIfOpen();
    }

    void SetWidgetLayer(bool behindWindows) {
        cfg_.widget_behind_windows = behindWindows;
        if (!cfg_.widget_pinned) {
            cfg_.widget_pinned = true;
        }
        SavePersistedConfig(cfg_);
        flyout_.SetWidgetConfig(cfg_.widget_pinned, cfg_.widget_behind_windows, cfg_.widget_x, cfg_.widget_y);
        if (!flyout_.IsVisible()) {
            flyout_.ShowPinnedAtSavedOrDefault(snap_);
        }
        SyncSettingsWindowIfOpen();
    }

    void ShowContextMenu(POINT* customPt = nullptr) {
        ApplyDarkThemeToWindow(hwnd_, true);

        HMENU hMenu = CreatePopupMenu();
        if (!hMenu) return;

        const wchar_t* openLabel = flyout_.IsVisible()
            ? i18n::Tr(i18n::StrId::MenuHidePanel)
            : i18n::Tr(i18n::StrId::MenuOpenPanel);
        AppendMenuW(hMenu, MF_STRING, IDM_OPEN_FLYOUT, openLabel);
        SetMenuDefaultItem(hMenu, IDM_OPEN_FLYOUT, FALSE);
        AppendMenuW(hMenu, MF_STRING, IDM_REFRESH_NOW, i18n::Tr(i18n::StrId::MenuRefreshNow));
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

        UINT pinFlags = MF_STRING | (cfg_.widget_pinned ? MF_CHECKED : MF_UNCHECKED);
        AppendMenuW(hMenu, pinFlags, IDM_TOGGLE_PIN, i18n::Tr(i18n::StrId::MenuPinWidget));

        HMENU hSubLayer = CreatePopupMenu();
        AppendMenuW(hSubLayer, MF_STRING, IDM_LAYER_TOPMOST, i18n::Tr(i18n::StrId::MenuLayerTop));
        AppendMenuW(hSubLayer, MF_STRING, IDM_LAYER_BOTTOM,  i18n::Tr(i18n::StrId::MenuLayerBottom));
        CheckMenuRadioItem(hSubLayer, IDM_LAYER_TOPMOST, IDM_LAYER_BOTTOM,
            cfg_.widget_behind_windows ? IDM_LAYER_BOTTOM : IDM_LAYER_TOPMOST, MF_BYCOMMAND);
        AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)hSubLayer, i18n::Tr(i18n::StrId::MenuWidgetPos));

        HMENU hSubMode = CreatePopupMenu();
        AppendMenuW(hSubMode, MF_STRING, IDM_MODE_SINGLE,     i18n::Tr(i18n::StrId::MenuModeSingle));
        AppendMenuW(hSubMode, MF_STRING, IDM_MODE_DUAL,       i18n::Tr(i18n::StrId::MenuModeDual));
        AppendMenuW(hSubMode, MF_STRING, IDM_MODE_SINGLE_NUM, i18n::Tr(i18n::StrId::MenuModeSNum));
        UINT checkedModeCmd = (cfg_.icon_mode == IconMode::SingleMinimal) ? IDM_MODE_SINGLE :
                              (cfg_.icon_mode == IconMode::SingleNumeric) ? IDM_MODE_SINGLE_NUM :
                                                                            IDM_MODE_DUAL;
        CheckMenuRadioItem(hSubMode, IDM_MODE_DUAL, IDM_MODE_SINGLE_NUM, checkedModeCmd, MF_BYCOMMAND);
        AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)hSubMode, i18n::Tr(i18n::StrId::MenuTrayMode));

        UINT startupFlags = MF_STRING | (IsStartupEnabled() ? MF_CHECKED : MF_UNCHECKED);
        AppendMenuW(hMenu, startupFlags, IDM_TOGGLE_STARTUP, i18n::Tr(i18n::StrId::StartupTitle));

        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hMenu, MF_STRING, IDM_OPEN_SETTINGS, i18n::Tr(i18n::StrId::MenuSettings));
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hMenu, MF_STRING, IDM_EXIT, i18n::Tr(i18n::StrId::MenuExit));

        POINT pt = {};
        if (customPt) pt = *customPt;
        else GetCursorPos(&pt);

        SetForegroundWindow(hwnd_);
        UINT cmd = TrackPopupMenuEx(hMenu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, hwnd_, nullptr);
        PostMessageW(hwnd_, WM_NULL, 0, 0);
        DestroyMenu(hMenu);

        if (settings_wnd_.IsOpen()) {
            SyncNativeMenuTheme(false);
        }

        switch (cmd) {
        case IDM_OPEN_FLYOUT:
            if (flyout_.IsVisible()) {
                flyout_.Hide();
            } else {
                if (snap_.mouse.sleeping && GetUserIdleSeconds() < 5.0) WakeMousePoller();
                flyout_.Show(GetTrayIconAnchorRect(TRAY_UID_PRIMARY), snap_);
            }
            break;
        case IDM_REFRESH_NOW:
            RefreshAllNow();
            break;
        case IDM_TOGGLE_PIN:
            TogglePinMode();
            break;
        case IDM_LAYER_TOPMOST:
            SetWidgetLayer(false);
            break;
        case IDM_LAYER_BOTTOM:
            SetWidgetLayer(true);
            break;
        case IDM_MODE_DUAL:
            if (cfg_.icon_mode != IconMode::DualNumeric) {
                cfg_.icon_mode = IconMode::DualNumeric;
                SavePersistedConfig(cfg_);
                AddOrUpdateTrayIcons(false);
                SyncSettingsWindowIfOpen();
            }
            break;
        case IDM_MODE_SINGLE:
            if (cfg_.icon_mode != IconMode::SingleMinimal) {
                cfg_.icon_mode = IconMode::SingleMinimal;
                SavePersistedConfig(cfg_);
                AddOrUpdateTrayIcons(false);
                SyncSettingsWindowIfOpen();
            }
            break;
        case IDM_MODE_SINGLE_NUM:
            if (cfg_.icon_mode != IconMode::SingleNumeric) {
                cfg_.icon_mode = IconMode::SingleNumeric;
                SavePersistedConfig(cfg_);
                AddOrUpdateTrayIcons(false);
                SyncSettingsWindowIfOpen();
            }
            break;
        case IDM_TOGGLE_STARTUP:
            SetStartupEnabled(!IsStartupEnabled());
            SyncSettingsWindowIfOpen();
            break;
        case IDM_OPEN_SETTINGS:
            OpenSettingsWindow();
            break;
        case IDM_EXIT:
            PostQuitMessage(0);
            break;
        }
    }

    void OnDevicesUpdated() {
        last_mouse_probe_tick_ = GetTickCount();
        device_mgr_.FillSnapshot(snap_, cfg_);

        if (snap_.mouse.live && snap_.mouse.pct >= 1) {
            sleep_backoff_sec_ = 10.0;
            KillTimer(hwnd_, TIMER_MOUSE_WAKE);
            mouse_wake_timer_active_ = false;
        } else if (snap_.mouse.sleeping) {
            if (!mouse_wake_timer_active_) {
                SetTimer(hwnd_, TIMER_MOUSE_WAKE, 5000, nullptr);
                mouse_wake_timer_active_ = true;
            }
        } else {
            KillTimer(hwnd_, TIMER_MOUSE_WAKE);
            mouse_wake_timer_active_ = false;
        }

        if (device_mgr_.HasPendingGraceCleanup()) {
            SetTimer(hwnd_, TIMER_BT_GRACE, 2500, nullptr);
        } else {
            KillTimer(hwnd_, TIMER_BT_GRACE);
        }

        SaveCacheToDisk();
        CheckLowAndFullBatteryAlerts();
        AddOrUpdateTrayIcons(false);
        flyout_.UpdateSnapshot(snap_);
        SyncSettingsWindowIfOpen();
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        BatteryTrayApp* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<BatteryTrayApp*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd_ = hwnd;
        } else {
            self = reinterpret_cast<BatteryTrayApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (self) return self->HandleMessage(msg, wParam, lParam);
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg != 0 && msg == msg_taskbar_created_) {
            AddOrUpdateTrayIcons(true);
            return 0;
        }
        if (msg != 0 && msg == msg_show_existing_) {
            if (snap_.mouse.sleeping && GetUserIdleSeconds() < 5.0) WakeMousePoller();
            flyout_.Show(GetTrayIconAnchorRect(TRAY_UID_PRIMARY), snap_);
            return 0;
        }

        switch (msg) {
        case WM_TRAY_CALLBACK: {
            UINT trayUid = (UINT)wParam;
            UINT ev = LOWORD(lParam);
            if (ev == WM_LBUTTONUP) {
                if (!flyout_.WasJustDeactivatedWithinMs(220)) {
                    if (snap_.mouse.sleeping && GetUserIdleSeconds() < 5.0) {
                        WakeMousePoller();
                    }
                    flyout_.Toggle(GetTrayIconAnchorRect(trayUid), snap_);
                }
                return 0;
            }
            if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
                if (!cfg_.widget_pinned && !settings_wnd_.IsOpen()) {
                    flyout_.Hide();
                }
                ShowContextMenu();
                return 0;
            }
            return 0;
        }

        case WM_APP_DEVICES_UPDATED:
            OnDevicesUpdated();
            return 0;

        case WM_APP_BT_UPDATED:
            device_mgr_.OnAsyncProviderUpdate();
            return 0;

        case WM_APP_REQUEST_REFRESH:
            RefreshAllNow();
            return 0;

        case WM_APP_TOGGLE_PIN:
            TogglePinMode();
            return 0;

        case WM_APP_WIDGET_MOVED:
            cfg_.widget_x = (int)(INT_PTR)wParam;
            cfg_.widget_y = (int)(INT_PTR)lParam;
            flyout_.SetWidgetConfig(cfg_.widget_pinned, cfg_.widget_behind_windows, cfg_.widget_x, cfg_.widget_y);
            SavePersistedConfig(cfg_);
            return 0;

        case WM_APP_OPEN_SETTINGS_NA: {
            int initX = (int)(INT_PTR)wParam;
            int initY = (int)(INT_PTR)lParam;
            OpenSettingsWindow(false, initX, initY);
            return 0;
        }

        case WM_APP_FLYOUT_NA: {
            if (wParam == 0) {
                flyout_.Hide();
            } else {
                RECT anchor = GetTrayIconAnchorRect(TRAY_UID_PRIMARY);
                if (lParam != 0) {
                    int ax = (int)(short)LOWORD(lParam);
                    int ay = (int)(short)HIWORD(lParam);
                    anchor = { ax - 8, ay - 8, ax + 8, ay + 8 };
                }
                flyout_.ShowPreviewNoActivate(anchor, snap_);
            }
            return 0;
        }

        case WM_APP_SET_LANG_NA: {
            constexpr size_t langCount = static_cast<size_t>(i18n::LangId::Count);
            const wchar_t* chosenCode = nullptr;
            if (wParam == 0) {
                chosenCode = L"auto";
            } else if (wParam >= 1 && static_cast<size_t>(wParam) <= langCount) {
                chosenCode = i18n::kLanguages[static_cast<size_t>(wParam) - 1].code;
            }
            if (chosenCode && _wcsicmp(cfg_.language, chosenCode) != 0) {
                PersistedConfig next = cfg_;
                wcsncpy_s(next.language, chosenCode, _TRUNCATE);
                OnSettingsConfigChanged(next, lParam != 0, false);
                SyncSettingsWindowIfOpen();
            }
            return 0;
        }

        case WM_APP_SHOW_CONTEXT_MENU: {
            POINT pt = { (LONG)(INT_PTR)wParam, (LONG)(INT_PTR)lParam };
            ShowContextMenu(&pt);
            return 0;
        }

        case WM_TIMER:
            if (wParam == TIMER_PERIODIC) {
                device_mgr_.RequestPoll();
            } else if (wParam == TIMER_HW_DEBOUNCE) {
                KillTimer(hwnd_, TIMER_HW_DEBOUNCE);
                RefreshAllNow();
            } else if (wParam == TIMER_MOUSE_WAKE) {
                if (snap_.mouse.sleeping) {
                    double sinceProbe = (GetTickCount() - last_mouse_probe_tick_) / 1000.0;
                    if (sinceProbe >= sleep_backoff_sec_ && GetUserIdleSeconds() < 4.0) {
                        sleep_backoff_sec_ = std::min((double)cfg_.poll_interval_sec, sleep_backoff_sec_ * 2.0);
                        WakeMousePoller();
                    }
                } else {
                    KillTimer(hwnd_, TIMER_MOUSE_WAKE);
                    mouse_wake_timer_active_ = false;
                }
            } else if (wParam == TIMER_BT_GRACE) {
                if (device_mgr_.HasPendingGraceCleanup()) {
                    device_mgr_.RequestPoll();
                } else {
                    KillTimer(hwnd_, TIMER_BT_GRACE);
                }
            } else if (wParam == TIMER_STARTUP_TRIM) {
                KillTimer(hwnd_, TIMER_STARTUP_TRIM);
                SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
            }
            return 0;

        case WM_DEVICECHANGE:
            if (wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVICEREMOVECOMPLETE || wParam == DBT_DEVNODES_CHANGED) {
                SetTimer(hwnd_, TIMER_HW_DEBOUNCE, 750, nullptr);
            }
            return TRUE;

        case WM_POWERBROADCAST:
            if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
                SetTimer(hwnd_, TIMER_HW_DEBOUNCE, 1500, nullptr);
            }
            return TRUE;

        case WM_SETTINGCHANGE:
            if (lParam && _wcsicmp(reinterpret_cast<const wchar_t*>(lParam), L"ImmersiveColorSet") == 0) {
                ApplyDarkThemeToWindow(hwnd_, true);
                AddOrUpdateTrayIcons(false);
                flyout_.RefreshAppearance();
                settings_wnd_.RefreshTheme();
            }
            return 0;

        case WM_DISPLAYCHANGE:
            AddOrUpdateTrayIcons(false);
            return 0;

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd_, msg, wParam, lParam);
    }

    HINSTANCE hinst_ = nullptr;
    HWND hwnd_ = nullptr;
    UINT msg_taskbar_created_ = 0;
    UINT msg_show_existing_ = 0;

    PersistedConfig cfg_ = {};
    BatterySnapshot snap_ = {};
    BatteryFlyout flyout_;
    SettingsWindow settings_wnd_;
    DeviceManager device_mgr_;

    HDEVNOTIFY hdev_notify_hid_ = nullptr;
    HDEVNOTIFY hdev_notify_bth_ = nullptr;

    DWORD last_mouse_probe_tick_ = 0;
    double sleep_backoff_sec_ = 10.0;
    bool mouse_wake_timer_active_ = false;

    bool primary_added_ = false;
    bool secondary_added_ = false;
    HICON icon_primary_ = nullptr;
    HICON icon_secondary_ = nullptr;

    std::map<std::wstring, bool> warned_low_by_id_;
    std::map<std::wstring, bool> notified_full_by_id_;
    std::map<std::wstring, bool> saw_charging_by_id_;
};

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR lpCmdLine, int) {
    // Optional diagnostic mode: BatteryTray.exe --dump-devices <path>
    if (lpCmdLine && wcsstr(lpCmdLine, L"--dump-devices") != nullptr) {
        const wchar_t* arg = wcsstr(lpCmdLine, L"--dump-devices") + 14;
        while (*arg == L' ' || *arg == L'"') ++arg;
        std::wstring outPath = arg;
        while (!outPath.empty() && (outPath.back() == L'"' || outPath.back() == L' ')) outPath.pop_back();

        PersistedConfig cfg = LoadPersistedConfig();
        DeviceManager dm;
        dm.Start(nullptr, cfg);
        Sleep(1200);
        auto devs = dm.GetDevices();
        dm.Stop();

        FILE* f = nullptr;
        if (!outPath.empty() && _wfopen_s(&f, outPath.c_str(), L"w, ccs=UTF-8") == 0 && f) {
            for (const auto& d : devs) {
                fwprintf(f, L"%ls | %ls | cat=%ls | src=%ls | pct=%d%% | chg=%d | mv=%d | conn=%d | live=%d\n",
                    d.id.c_str(), d.EffectiveName().c_str(),
                    DeviceCategoryToString(d.category), BatterySourceToString(d.source),
                    d.percent, d.isCharging ? 1 : 0, d.voltageMv, d.connected ? 1 : 0, d.live ? 1 : 0);
            }
            fclose(f);
        }
        return 0;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    InitNativeDarkThemeSupport();

    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    WSADATA wsa = {};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    UINT showExistingMsg = RegisterWindowMessageW(L"BatteryTrayNativeShowFlyoutMsg");
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Local\\BatteryTrayNativeSingleInstanceMutex");
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(kHostWndClass, nullptr);
        if (existing) {
            PostMessageW(existing, showExistingMsg, 0, 0);
        }
        CloseHandle(hMutex);
        WSACleanup();
        if (SUCCEEDED(hrCom)) CoUninitialize();
        return 0;
    }

    int exitCode = 0;
    {
        BatteryTrayApp app;
        if (app.Init(hInst, showExistingMsg)) {
            exitCode = app.Run();
        }
    }

    if (hMutex) CloseHandle(hMutex);
    WSACleanup();
    if (SUCCEEDED(hrCom)) CoUninitialize();
    return exitCode;
}
