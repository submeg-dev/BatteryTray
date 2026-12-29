#include "gamepad_provider.h"
#include <setupapi.h>
#include <hidsdi.h>
#include <cstdio>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "hid.lib")

namespace {

// Minimal XInput battery definitions (no xinput.h / xinput.lib static dependency)
constexpr BYTE kXInputDevTypeGamepad    = 0x00;
constexpr BYTE kXInputBatTypeDisconnect = 0x00;
constexpr BYTE kXInputBatTypeWired      = 0x01;
constexpr BYTE kXInputBatLevelEmpty     = 0x00;
constexpr BYTE kXInputBatLevelLow       = 0x01;
constexpr BYTE kXInputBatLevelMedium    = 0x02;
constexpr BYTE kXInputBatLevelFull      = 0x03;

struct XInputBatteryInfoLocal {
    BYTE BatteryType;
    BYTE BatteryLevel;
};

using XInputGetBatteryInformationFn = DWORD(WINAPI*)(DWORD, BYTE, XInputBatteryInfoLocal*);

constexpr USHORT kSonyVid        = 0x054C;
constexpr USHORT kPidDualSense   = 0x0CE6;
constexpr USHORT kPidDualSenseEd = 0x0DF2;
constexpr USHORT kPidDualShock4A = 0x05C4;
constexpr USHORT kPidDualShock4B = 0x09CC;

bool IsSupportedSonyPid(USHORT pid) {
    return pid == kPidDualSense || pid == kPidDualSenseEd ||
           pid == kPidDualShock4A || pid == kPidDualShock4B;
}

bool HasAnyXInputHidDevicePresent() {
    GUID hidGuid = {};
    HidD_GetHidGuid(&hidGuid);
    HDEVINFO hDevInfo = SetupDiGetClassDevsW(&hidGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hDevInfo == INVALID_HANDLE_VALUE) return false;

    bool found = false;
    SP_DEVICE_INTERFACE_DATA ifData = {};
    ifData.cbSize = sizeof(ifData);
    std::vector<uint8_t> detailBuf;

    for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(hDevInfo, nullptr, &hidGuid, idx, &ifData); ++idx) {
        DWORD reqSize = 0;
        SetupDiGetDeviceInterfaceDetailW(hDevInfo, &ifData, nullptr, 0, &reqSize, nullptr);
        if (reqSize == 0) continue;
        detailBuf.resize(reqSize);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detailBuf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(hDevInfo, &ifData, detail, reqSize, nullptr, nullptr)) continue;

        std::wstring low = BtToLowerW(detail->DevicePath);
        if (low.find(L"ig_") != std::wstring::npos || low.find(L"vid_045e") != std::wstring::npos) {
            found = true;
            break;
        }
    }
    SetupDiDestroyDeviceInfoList(hDevInfo);
    return found;
}

} // namespace

void GamepadProvider::Shutdown() {
    if (xinput_dll_) {
        FreeLibrary(xinput_dll_);
        xinput_dll_ = nullptr;
        fn_get_battery_ = nullptr;
        xinput_tried_ = false;
    }
}

void GamepadProvider::Poll(std::vector<BatteryDevice>& outDevices) {
    PollXInput(outDevices);
    PollSonyDualSenseDualShock(outDevices);
}

void GamepadProvider::PollXInput(std::vector<BatteryDevice>& outDevices) {
    // Only load xinput DLL dynamically when an Xbox/XInput HID device is actually present
    if (!xinput_dll_) {
        if (!HasAnyXInputHidDevicePresent()) {
            return;
        }
        if (!xinput_tried_) {
            xinput_tried_ = true;
            xinput_dll_ = LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!xinput_dll_) {
                xinput_dll_ = LoadLibraryExW(L"xinput1_3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            }
            if (xinput_dll_) {
                fn_get_battery_ = reinterpret_cast<void*>(
                    GetProcAddress(xinput_dll_, "XInputGetBatteryInformation"));
            }
        }
    }

    if (!fn_get_battery_) return;
    auto fnGetBat = reinterpret_cast<XInputGetBatteryInformationFn>(fn_get_battery_);

    ULONGLONG now = GetTickCount64();
    bool anyFound = false;
    for (DWORD userIdx = 0; userIdx < 4; ++userIdx) {
        XInputBatteryInfoLocal info = {};
        if (fnGetBat(userIdx, kXInputDevTypeGamepad, &info) != ERROR_SUCCESS) {
            continue;
        }
        if (info.BatteryType == kXInputBatTypeDisconnect) {
            continue;
        }
        anyFound = true;

        int pct = -1;
        bool wired = (info.BatteryType == kXInputBatTypeWired);
        if (wired) {
            pct = 100;
        } else {
            switch (info.BatteryLevel) {
            case kXInputBatLevelEmpty:  pct = 10;  break;
            case kXInputBatLevelLow:    pct = 25;  break;
            case kXInputBatLevelMedium: pct = 60;  break;
            case kXInputBatLevelFull:   pct = 100; break;
            default:                    pct = -1;  break;
            }
        }
        if (pct < 0) continue;

        wchar_t idBuf[32];
        wchar_t nameBuf[64];
        swprintf_s(idBuf, L"xinput:%lu", userIdx);
        if (userIdx == 0) wcscpy_s(nameBuf, L"Xbox Controller");
        else swprintf_s(nameBuf, L"Xbox Controller #%lu", userIdx + 1);

        BatteryDevice dev;
        dev.id = idBuf;
        dev.name = nameBuf;
        dev.displayName = nameBuf;
        dev.category = DeviceCategory::Gamepad;
        dev.percent = pct;
        dev.isCharging = false;
        dev.voltageMv = 0;
        dev.connected = true;
        dev.live = true;
        dev.wired = wired;
        dev.source = BatterySource::XInput;
        dev.lastSeenTick = now;
        dev.priority = 20;
        outDevices.push_back(std::move(dev));
    }

    // If all Xbox controllers were disconnected, unload xinput DLL to keep RAM minimal
    if (!anyFound && xinput_dll_) {
        Shutdown();
    }
}

void GamepadProvider::PollSonyDualSenseDualShock(std::vector<BatteryDevice>& outDevices) {
    GUID hidGuid = {};
    HidD_GetHidGuid(&hidGuid);
    HDEVINFO hDevInfo = SetupDiGetClassDevsW(&hidGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hDevInfo == INVALID_HANDLE_VALUE) {
        return;
    }

    SP_DEVICE_INTERFACE_DATA ifData = {};
    ifData.cbSize = sizeof(ifData);
    std::vector<uint8_t> detailBuf;

    for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(hDevInfo, nullptr, &hidGuid, idx, &ifData); ++idx) {
        DWORD reqSize = 0;
        SetupDiGetDeviceInterfaceDetailW(hDevInfo, &ifData, nullptr, 0, &reqSize, nullptr);
        if (reqSize == 0) continue;

        detailBuf.resize(reqSize);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detailBuf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(hDevInfo, &ifData, detail, reqSize, nullptr, nullptr)) {
            continue;
        }

        std::wstring lowPath = BtToLowerW(detail->DevicePath);
        if (lowPath.find(L"054c") == std::wstring::npos) {
            continue;
        }

        HANDLE hMeta = CreateFileW(detail->DevicePath, 0,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hMeta == INVALID_HANDLE_VALUE) continue;

        HIDD_ATTRIBUTES attr = {};
        attr.Size = sizeof(attr);
        PHIDP_PREPARSED_DATA preparsed = nullptr;
        USHORT inLen = 0;
        bool matched = false;
        if (HidD_GetAttributes(hMeta, &attr) &&
            attr.VendorID == kSonyVid &&
            IsSupportedSonyPid(attr.ProductID) &&
            HidD_GetPreparsedData(hMeta, &preparsed)) {
            HIDP_CAPS caps = {};
            if (HidP_GetCaps(preparsed, &caps) == HIDP_STATUS_SUCCESS &&
                caps.UsagePage == 0x01 && caps.Usage == 0x05 &&
                caps.InputReportByteLength >= 64) {
                inLen = caps.InputReportByteLength;
                matched = true;
            }
            HidD_FreePreparsedData(preparsed);
        }
        CloseHandle(hMeta);

        if (!matched) continue;

        // Passive read-only HID input report (never sends output reports)
        HANDLE h = CreateFileW(detail->DevicePath, GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;

        HANDLE hEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hEv) {
            CloseHandle(h);
            continue;
        }

        std::vector<uint8_t> rx(inLen, 0);
        OVERLAPPED ov = {};
        ov.hEvent = hEv;
        DWORD rd = 0;
        BOOL rok = ReadFile(h, rx.data(), inLen, &rd, &ov);
        if (!rok && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(hEv, 120) == WAIT_OBJECT_0) {
                rok = GetOverlappedResult(h, &ov, &rd, FALSE);
            } else {
                CancelIo(h);
                WaitForSingleObject(hEv, 15);
            }
        }

        CloseHandle(hEv);
        CloseHandle(h);

        if (!rok || rd < 33) continue;

        int pct = -1;
        bool charging = false;
        bool isBt = false;
        bool isDualSense = (attr.ProductID == kPidDualSense || attr.ProductID == kPidDualSenseEd);

        if (isDualSense) {
            if (rx[0] == 0x01 && rd >= 54) {
                uint8_t bat = rx[53];
                int lvl = bat & 0x0F;
                int st = (bat >> 4) & 0x0F;
                pct = (lvl >= 10) ? 100 : (lvl * 10 + 5);
                charging = (st == 1);
                if (st == 2) pct = 100;
            } else if (rx[0] == 0x31 && rd >= 55) {
                isBt = true;
                uint8_t bat = rx[54];
                int lvl = bat & 0x0F;
                int st = (bat >> 4) & 0x0F;
                pct = (lvl >= 10) ? 100 : (lvl * 10 + 5);
                charging = (st == 1);
                if (st == 2) pct = 100;
            }
        } else {
            // DualShock 4
            if (rx[0] == 0x01 && rd >= 31) {
                uint8_t bat = rx[30];
                int lvl = bat & 0x0F;
                bool cable = (bat & 0x10) != 0;
                pct = (lvl >= 10) ? 100 : (lvl * 10 + 5);
                charging = cable && (pct < 100);
            } else if (rx[0] == 0x11 && rd >= 33) {
                isBt = true;
                uint8_t bat = rx[32];
                int lvl = bat & 0x0F;
                bool cable = (bat & 0x10) != 0;
                pct = (lvl >= 10) ? 100 : (lvl * 10 + 5);
                charging = cable && (pct < 100);
            }
        }

        if (pct < 0 || pct > 100) continue;

        wchar_t idBuf[64];
        swprintf_s(idBuf, L"hid:%04x:%04x", attr.VendorID, attr.ProductID);

        BatteryDevice dev;
        dev.id = idBuf;
        dev.name = (attr.ProductID == kPidDualSenseEd) ? L"DualSense Edge" :
                   (isDualSense ? L"DualSense" : L"DualShock 4");
        dev.displayName = dev.name;
        dev.category = DeviceCategory::Gamepad;
        dev.percent = pct;
        dev.isCharging = charging;
        dev.voltageMv = 0;
        dev.connected = true;
        dev.live = true;
        dev.wired = !isBt;
        dev.source = isBt ? BatterySource::Bluetooth : BatterySource::HID;
        dev.lastSeenTick = GetTickCount64();
        dev.vid = attr.VendorID;
        dev.pid = attr.ProductID;
        dev.priority = 25;
        outDevices.push_back(std::move(dev));
    }

    SetupDiDestroyDeviceInfoList(hDevInfo);
}
