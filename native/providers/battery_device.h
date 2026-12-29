#pragma once
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <cwctype>
#include <string>
#include <vector>

enum class DeviceCategory : uint8_t {
    Mouse = 0,
    Keyboard,
    Headphones,
    Earbuds,
    ChargingCase,
    Gamepad,
    Laptop,
    Other
};

enum class BatterySource : uint8_t {
    Bluetooth = 0,
    BLE,
    HID,
    XInput,
    System
};

struct BatteryDevice {
    std::wstring id;                        // Stable unique persistent key (e.g. "hid:3554:f58a", "bt:aabbccddeeff")
    std::wstring name;                      // Real resolved name
    std::wstring displayName;               // Custom user alias if configured, else name
    DeviceCategory category = DeviceCategory::Other;
    int percent = -1;                       // 0..100, or -1 if unknown
    bool isCharging = false;
    int voltageMv = 0;                      // Optional (0 if not applicable)
    bool connected = false;
    BatterySource source = BatterySource::Bluetooth;
    ULONGLONG lastSeenTick = 0;             // GetTickCount64()

    // Extended internal metadata for deduplication, TWS grouping & UI projection
    bool live = false;                      // Actively reporting right now vs cached/sleeping
    bool wired = false;
    bool sleeping = false;
    bool isTwsChild = false;                // True for L/R/Case individual entries
    wchar_t twsRole = 0;                    // L'L', L'R', L'C', or 0
    bool lidOpen = false;                   // TWS charging case lid state
    bool inEar = false;                     // TWS wear state
    bool outOfCase = false;                 // TWS out-of-case state
    uint64_t btAddress = 0;                 // 48-bit Bluetooth MAC if applicable
    uint16_t vid = 0;                       // USB/HID Vendor ID if applicable
    uint16_t pid = 0;                       // USB/HID Product ID if applicable
    int priority = 0;                       // Higher wins during deduplication

    const std::wstring& EffectiveName() const {
        return !displayName.empty() ? displayName : name;
    }
};

class IBatteryProvider {
public:
    virtual ~IBatteryProvider() = default;
    virtual const wchar_t* Name() const = 0;
    virtual void Poll(std::vector<BatteryDevice>& outDevices) = 0;
    virtual void Shutdown() {}
};

inline std::wstring BtToLowerW(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

inline std::wstring BtTrimW(std::wstring s) {
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    return s;
}

inline const wchar_t* DeviceCategoryToString(DeviceCategory c) {
    switch (c) {
    case DeviceCategory::Mouse:        return L"Mouse";
    case DeviceCategory::Keyboard:     return L"Keyboard";
    case DeviceCategory::Headphones:   return L"Headphones";
    case DeviceCategory::Earbuds:      return L"Earbuds";
    case DeviceCategory::ChargingCase: return L"ChargingCase";
    case DeviceCategory::Gamepad:      return L"Gamepad";
    case DeviceCategory::Laptop:       return L"Laptop";
    default:                           return L"Other";
    }
}

inline const wchar_t* BatterySourceToString(BatterySource s) {
    switch (s) {
    case BatterySource::Bluetooth: return L"Bluetooth";
    case BatterySource::BLE:       return L"BLE";
    case BatterySource::HID:       return L"HID";
    case BatterySource::XInput:    return L"XInput";
    case BatterySource::System:    return L"System";
    default:                       return L"Other";
    }
}

inline bool IsGenericDeviceName(const std::wstring& raw) {
    std::wstring low = BtToLowerW(BtTrimW(raw));
    if (low.empty() || low.size() < 2) return true;

    static const wchar_t* kExactGeneric[] = {
        L"wireless mouse",
        L"wireless mouse -1k",
        L"wireless mouse -2k",
        L"wireless mouse -4k",
        L"wireless mouse -8k",
        L"2.4g wireless mouse",
        L"2.4g mouse",
        L"2.4g wireless receiver",
        L"wireless receiver",
        L"usb receiver",
        L"gaming mouse",
        L"usb gaming mouse",
        L"hid-compliant mouse",
        L"battery service",
        L"bluetooth audio",
        L"bluetooth device",
        L"bluetooth low energy gatt compliant hid device",
        L"atk / vxe mouse",
        L"atk gaming mouse",
        L"ratón inalámbrico",
        L"auriculares bluetooth",
        L"dongle",
        L"2.4g dongle",
        L"8k dongle"
    };
    for (const wchar_t* g : kExactGeneric) {
        if (low == g) return true;
    }

    if (low.find(L"wireless mouse -") != std::wstring::npos) return true;
    if (low.find(L"2.4g wireless mouse") != std::wstring::npos) return true;
    if (low.find(L"usb receiver") != std::wstring::npos && low.size() <= 16) return true;
    if (low.find(L"battery service") != std::wstring::npos) return true;
    return false;
}
