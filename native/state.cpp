#include "state.h"
#include <shlobj.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <algorithm>
#include <cstdio>
#include <cwctype>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "dwmapi.lib")

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

static constexpr const wchar_t* kRunKeyPath   = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static constexpr const wchar_t* kRunValueName = L"BatteryTrayMonitor";

namespace {

enum class PreferredAppMode : int {
    Default    = 0,
    AllowDark  = 1,
    ForceDark  = 2,
    ForceLight = 3,
    Max        = 4
};

struct RTL_OSVERSIONINFOW_LOCAL {
    ULONG dwOSVersionInfoSize;
    ULONG dwMajorVersion;
    ULONG dwMinorVersion;
    ULONG dwBuildNumber;
    ULONG dwPlatformId;
    WCHAR szCSDVersion[128];
};

using RtlGetVersionFn          = LONG(WINAPI*)(RTL_OSVERSIONINFOW_LOCAL*);
using AllowDarkModeForWindowFn = BOOL(WINAPI*)(HWND, BOOL);
using SetPreferredAppModeFn    = PreferredAppMode(WINAPI*)(PreferredAppMode);
using AllowDarkModeForAppFn    = BOOL(WINAPI*)(BOOL);
using FlushMenuThemesFn        = void(WINAPI*)();

struct UxThemeDarkApi {
    bool initialized = false;
    ULONG buildNumber = 0;
    HMODULE hUxTheme = nullptr;
    AllowDarkModeForWindowFn fnAllowDarkWindow = nullptr;
    SetPreferredAppModeFn fnSetPreferredAppMode = nullptr;
    AllowDarkModeForAppFn fnAllowDarkApp = nullptr;
    FlushMenuThemesFn fnFlushMenuThemes = nullptr;

    void EnsureLoaded() {
        if (initialized) return;
        initialized = true;

        INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES };
        InitCommonControlsEx(&icc);

        HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
        if (hNtdll) {
            auto fnVer = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(hNtdll, "RtlGetVersion"));
            if (fnVer) {
                RTL_OSVERSIONINFOW_LOCAL osvi = {};
                osvi.dwOSVersionInfoSize = sizeof(osvi);
                if (fnVer(&osvi) == 0) {
                    buildNumber = osvi.dwBuildNumber;
                }
            }
        }

        if (buildNumber < 17763) return;

        hUxTheme = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!hUxTheme) return;

        fnAllowDarkWindow = reinterpret_cast<AllowDarkModeForWindowFn>(
            GetProcAddress(hUxTheme, MAKEINTRESOURCEA(133)));
        if (buildNumber >= 18362) {
            fnSetPreferredAppMode = reinterpret_cast<SetPreferredAppModeFn>(
                GetProcAddress(hUxTheme, MAKEINTRESOURCEA(135)));
        } else {
            fnAllowDarkApp = reinterpret_cast<AllowDarkModeForAppFn>(
                GetProcAddress(hUxTheme, MAKEINTRESOURCEA(135)));
        }
        fnFlushMenuThemes = reinterpret_cast<FlushMenuThemesFn>(
            GetProcAddress(hUxTheme, MAKEINTRESOURCEA(136)));
    }
};

static UxThemeDarkApi g_uxDark;

} // namespace

std::wstring GetStateIniPath() {
    wchar_t appData[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appData))) {
        std::wstring dir = std::wstring(appData) + L"\\BatteryTray";
        CreateDirectoryW(dir.c_str(), nullptr);
        std::wstring cfgPath = dir + L"\\config.ini";
        if (GetFileAttributesW(cfgPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
            std::wstring legacyPath = dir + L"\\native_state.ini";
            if (GetFileAttributesW(legacyPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
                CopyFileW(legacyPath.c_str(), cfgPath.c_str(), TRUE);
            }
        }
        return cfgPath;
    }
    return L"config.ini";
}

static int ClampPctOrMinusOne(int v) {
    return (v >= 1 && v <= 100) ? v : -1;
}

PersistedConfig LoadPersistedConfig() {
    PersistedConfig cfg;
    std::wstring path = GetStateIniPath();

    int mode = GetPrivateProfileIntW(L"Settings", L"IconMode", 0, path.c_str());
    if (mode == 1)      cfg.icon_mode = IconMode::SingleMinimal;
    else if (mode == 2) cfg.icon_mode = IconMode::SingleNumeric;
    else                cfg.icon_mode = IconMode::DualNumeric;

    int interval = GetPrivateProfileIntW(L"Settings", L"PollIntervalSec", 150, path.c_str());
    if (interval < 60) interval = 60;
    if (interval > 600) interval = 600;
    cfg.poll_interval_sec = interval;

    int opacity = GetPrivateProfileIntW(L"Settings", L"FlyoutOpacityPct", kDefaultFlyoutOpacityPct, path.c_str());
    cfg.flyout_opacity_pct = std::max(kMinFlyoutOpacityPct, std::min(kMaxFlyoutOpacityPct, opacity));

    cfg.show_mouse      = (GetPrivateProfileIntW(L"Settings", L"ShowMouse", 1, path.c_str()) != 0);
    cfg.show_headphones = (GetPrivateProfileIntW(L"Settings", L"ShowHeadphones", 1, path.c_str()) != 0);
    cfg.show_case       = (GetPrivateProfileIntW(L"Settings", L"ShowCase", 1, path.c_str()) != 0);
    cfg.advanced_tws_ble = (GetPrivateProfileIntW(L"Settings", L"AdvancedTwsBle", 0, path.c_str()) != 0);

    GetPrivateProfileStringW(L"Settings", L"Language", L"auto", cfg.language, 16, path.c_str());
    if (cfg.language[0] == L'\0') wcscpy_s(cfg.language, L"auto");

    {
        auto hiddenMap = LoadIniSectionMap(L"HiddenDevices");
        for (const auto& kv : hiddenMap) {
            if (kv.second == L"1") {
                cfg.hidden_devices[kv.first] = true;
            }
        }
    }

    cfg.widget_pinned = (GetPrivateProfileIntW(L"Widget", L"Pinned", 0, path.c_str()) != 0);
    cfg.widget_behind_windows = (GetPrivateProfileIntW(L"Widget", L"BehindWindows", 0, path.c_str()) != 0);
    cfg.widget_x = (int)GetPrivateProfileIntW(L"Widget", L"PosX", kWidgetPosUnset, path.c_str());
    cfg.widget_y = (int)GetPrivateProfileIntW(L"Widget", L"PosY", kWidgetPosUnset, path.c_str());

    cfg.last_mouse_pct = ClampPctOrMinusOne(GetPrivateProfileIntW(L"Cache", L"MousePct", -1, path.c_str()));
    cfg.last_mouse_mv = GetPrivateProfileIntW(L"Cache", L"MouseMv", 0, path.c_str());
    cfg.last_left_pct = ClampPctOrMinusOne(GetPrivateProfileIntW(L"Cache", L"LeftPct", -1, path.c_str()));
    cfg.last_right_pct = ClampPctOrMinusOne(GetPrivateProfileIntW(L"Cache", L"RightPct", -1, path.c_str()));
    cfg.last_case_pct = ClampPctOrMinusOne(GetPrivateProfileIntW(L"Cache", L"CasePct", -1, path.c_str()));

    wchar_t macBuf[32] = {};
    GetPrivateProfileStringW(L"Cache", L"BtMac", L"", macBuf, 32, path.c_str());
    if (macBuf[0] != L'\0') {
        uint64_t parsedMac = wcstoull(macBuf, nullptr, 16);
        if (parsedMac != 0) cfg.bt_mac_addr = parsedMac;
    }

    GetPrivateProfileStringW(L"Cache", L"MouseName", L"", cfg.last_mouse_name, 64, path.c_str());
    GetPrivateProfileStringW(L"Cache", L"BtName", L"", cfg.last_bt_name, 64, path.c_str());

    return cfg;
}

static void WriteIniInt(const wchar_t* section, const wchar_t* key, int val, const std::wstring& path) {
    wchar_t buf[32];
    swprintf_s(buf, L"%d", val);
    WritePrivateProfileStringW(section, key, buf, path.c_str());
}

void SavePersistedConfig(const PersistedConfig& cfg) {
    std::wstring path = GetStateIniPath();
    WriteIniInt(L"Settings", L"IconMode", (int)cfg.icon_mode, path);
    WriteIniInt(L"Settings", L"PollIntervalSec", cfg.poll_interval_sec, path);
    WriteIniInt(L"Settings", L"FlyoutOpacityPct",
        std::max(kMinFlyoutOpacityPct, std::min(kMaxFlyoutOpacityPct, cfg.flyout_opacity_pct)), path);
    WriteIniInt(L"Settings", L"ShowMouse", cfg.show_mouse ? 1 : 0, path);
    WriteIniInt(L"Settings", L"ShowHeadphones", cfg.show_headphones ? 1 : 0, path);
    WriteIniInt(L"Settings", L"ShowCase", cfg.show_case ? 1 : 0, path);
    WriteIniInt(L"Settings", L"AdvancedTwsBle", cfg.advanced_tws_ble ? 1 : 0, path);
    WritePrivateProfileStringW(L"Settings", L"Language",
        (cfg.language[0] != L'\0') ? cfg.language : L"auto", path.c_str());

    WriteIniInt(L"Widget", L"Pinned", cfg.widget_pinned ? 1 : 0, path);
    WriteIniInt(L"Widget", L"BehindWindows", cfg.widget_behind_windows ? 1 : 0, path);
    if (cfg.widget_x != kWidgetPosUnset && cfg.widget_y != kWidgetPosUnset) {
        WriteIniInt(L"Widget", L"PosX", cfg.widget_x, path);
        WriteIniInt(L"Widget", L"PosY", cfg.widget_y, path);
    }

    WriteIniInt(L"Cache", L"MousePct", cfg.last_mouse_pct, path);
    WriteIniInt(L"Cache", L"MouseMv", cfg.last_mouse_mv, path);
    WriteIniInt(L"Cache", L"LeftPct", cfg.last_left_pct, path);
    WriteIniInt(L"Cache", L"RightPct", cfg.last_right_pct, path);
    WriteIniInt(L"Cache", L"CasePct", cfg.last_case_pct, path);

    if (cfg.bt_mac_addr != 0) {
        wchar_t macBuf[32];
        swprintf_s(macBuf, L"%012llX", (unsigned long long)cfg.bt_mac_addr);
        WritePrivateProfileStringW(L"Cache", L"BtMac", macBuf, path.c_str());
    }
    if (cfg.last_mouse_name[0] != L'\0') {
        WritePrivateProfileStringW(L"Cache", L"MouseName", cfg.last_mouse_name, path.c_str());
    }
    if (cfg.last_bt_name[0] != L'\0') {
        WritePrivateProfileStringW(L"Cache", L"BtName", cfg.last_bt_name, path.c_str());
    }
}

std::map<std::wstring, std::wstring> LoadIniSectionMap(const wchar_t* section) {
    std::map<std::wstring, std::wstring> result;
    std::wstring path = GetStateIniPath();
    std::vector<wchar_t> buf(16384, 0);
    DWORD chars = GetPrivateProfileSectionW(section, buf.data(), static_cast<DWORD>(buf.size()), path.c_str());
    if (chars == 0) return result;

    const wchar_t* p = buf.data();
    while (*p != L'\0') {
        std::wstring entry(p);
        size_t eq = entry.find(L'=');
        if (eq != std::wstring::npos && eq > 0) {
            std::wstring key = BtTrimW(entry.substr(0, eq));
            std::wstring val = BtTrimW(entry.substr(eq + 1));
            if (!key.empty() && !val.empty()) {
                result[key] = val;
            }
        }
        p += entry.size() + 1;
    }
    return result;
}

void SaveIniSectionValue(const wchar_t* section, const std::wstring& key, const std::wstring& value) {
    if (key.empty()) return;
    std::wstring path = GetStateIniPath();
    WritePrivateProfileStringW(section, key.c_str(), value.empty() ? nullptr : value.c_str(), path.c_str());
}

static std::wstring GetOwnExeCommand() {
    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    return std::wstring(L"\"") + exePath + L"\"";
}

bool IsStartupEnabled() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_READ, &hKey) != ERROR_SUCCESS)
        return false;

    wchar_t val[1024] = {};
    DWORD sz = sizeof(val);
    DWORD type = 0;
    LSTATUS st = RegQueryValueExW(hKey, kRunValueName, nullptr, &type, (LPBYTE)val, &sz);
    RegCloseKey(hKey);
    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ))
        return false;
    return val[0] != L'\0';
}

bool SetStartupEnabled(bool enabled) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_SET_VALUE | KEY_READ, &hKey) != ERROR_SUCCESS)
        return false;

    LSTATUS st = ERROR_SUCCESS;
    if (enabled) {
        std::wstring cmd = GetOwnExeCommand();
        st = RegSetValueExW(hKey, kRunValueName, 0, REG_SZ,
            (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        st = RegDeleteValueW(hKey, kRunValueName);
        if (st == ERROR_FILE_NOT_FOUND) st = ERROR_SUCCESS;
    }
    RegCloseKey(hKey);
    return st == ERROR_SUCCESS;
}

void MigratePythonStartupIfPresent() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_READ | KEY_SET_VALUE, &hKey) != ERROR_SUCCESS)
        return;

    wchar_t val[1024] = {};
    DWORD sz = sizeof(val);
    DWORD type = 0;
    if (RegQueryValueExW(hKey, kRunValueName, nullptr, &type, (LPBYTE)val, &sz) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        std::wstring low = val;
        for (auto& c : low) c = (wchar_t)towlower(c);
        // Cleanly replace legacy Python startup entry or stale path with the native .exe
        if (low.find(L"python") != std::wstring::npos || low.find(L".pyw") != std::wstring::npos || low.find(L".vbs") != std::wstring::npos) {
            std::wstring cmd = GetOwnExeCommand();
            RegSetValueExW(hKey, kRunValueName, 0, REG_SZ,
                (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
        }
    }
    RegCloseKey(hKey);
}

bool IsSystemLightTheme(bool forTaskbar) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD val = 0;
    DWORD sz = sizeof(val);
    const wchar_t* valueName = forTaskbar ? L"SystemUsesLightTheme" : L"AppsUseLightTheme";
    LSTATUS st = RegQueryValueExW(hKey, valueName, nullptr, nullptr, (LPBYTE)&val, &sz);
    RegCloseKey(hKey);
    return (st == ERROR_SUCCESS) ? (val != 0) : false;
}

void InitNativeDarkThemeSupport() {
    g_uxDark.EnsureLoaded();
    SyncNativeMenuTheme(true);
}

void SyncNativeMenuTheme(bool forTaskbarMenu) {
    g_uxDark.EnsureLoaded();
    bool useDark = !IsSystemLightTheme(forTaskbarMenu);
    if (g_uxDark.fnSetPreferredAppMode) {
        g_uxDark.fnSetPreferredAppMode(useDark ? PreferredAppMode::ForceDark : PreferredAppMode::ForceLight);
    } else if (g_uxDark.fnAllowDarkApp) {
        g_uxDark.fnAllowDarkApp(useDark ? TRUE : FALSE);
    }
    if (g_uxDark.fnFlushMenuThemes) {
        g_uxDark.fnFlushMenuThemes();
    }
}

void ApplyDarkThemeToWindow(HWND hwnd, bool forTaskbarMenu) {
    if (!hwnd) return;
    g_uxDark.EnsureLoaded();
    bool useDark = !IsSystemLightTheme(forTaskbarMenu);

    SyncNativeMenuTheme(forTaskbarMenu);

    if (g_uxDark.fnAllowDarkWindow) {
        g_uxDark.fnAllowDarkWindow(hwnd, useDark ? TRUE : FALSE);
    }

    BOOL darkAttr = useDark ? TRUE : FALSE;
    if (FAILED(DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkAttr, sizeof(darkAttr)))) {
        constexpr DWORD kDwmwaImmersiveDarkLegacy = 19;
        DwmSetWindowAttribute(hwnd, kDwmwaImmersiveDarkLegacy, &darkAttr, sizeof(darkAttr));
    }
}
