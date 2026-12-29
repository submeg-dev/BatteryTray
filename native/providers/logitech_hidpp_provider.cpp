#include "logitech_hidpp_provider.h"
#include <setupapi.h>
#include <hidsdi.h>
#include <algorithm>
#include <cstdio>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "hid.lib")

namespace {

constexpr USHORT kLogitechVid = 0x046D;
constexpr uint8_t kHidppShortReport = 0x10; // 7 bytes
constexpr uint8_t kHidppLongReport  = 0x11; // 20 bytes
constexpr uint8_t kHidppSwId        = 0x0A; // Distinct software ID for matching replies

bool HidppTransact(HANDLE h, HANDLE hEv, uint8_t reportId, USHORT outLen, USHORT inLen,
                   uint8_t devIdx, uint8_t featIdx, uint8_t funcId,
                   const uint8_t* params, size_t paramLen,
                   int timeoutMs, std::vector<uint8_t>& outResp) {
    size_t txLen = (reportId == kHidppLongReport) ? 20 : 7;
    if (outLen < txLen) return false;

    std::vector<uint8_t> tx(outLen, 0);
    tx[0] = reportId;
    tx[1] = devIdx;
    tx[2] = featIdx;
    tx[3] = static_cast<uint8_t>(((funcId & 0x0F) << 4) | (kHidppSwId & 0x0F));
    for (size_t i = 0; i < paramLen && (4 + i) < txLen; ++i) {
        tx[4 + i] = params[i];
    }

    HidD_FlushQueue(h);

    OVERLAPPED ovW = {};
    ovW.hEvent = hEv;
    ResetEvent(hEv);
    DWORD written = 0;
    BOOL wok = WriteFile(h, tx.data(), static_cast<DWORD>(outLen), &written, &ovW);
    if (!wok && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(hEv, 80) == WAIT_OBJECT_0) {
            wok = GetOverlappedResult(h, &ovW, &written, FALSE);
        } else {
            CancelIo(h);
            WaitForSingleObject(hEv, 15);
            return false;
        }
    }
    if (!wok) return false;

    ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    std::vector<uint8_t> rx(inLen >= 20 ? inLen : 20, 0);

    for (int attempt = 0; attempt < 5; ++attempt) {
        ULONGLONG now = GetTickCount64();
        if (now >= deadline) break;
        DWORD rem = static_cast<DWORD>(deadline - now);

        std::fill(rx.begin(), rx.end(), static_cast<uint8_t>(0));
        OVERLAPPED ovR = {};
        ovR.hEvent = hEv;
        ResetEvent(hEv);
        DWORD rd = 0;
        BOOL rok = ReadFile(h, rx.data(), static_cast<DWORD>(rx.size()), &rd, &ovR);
        if (!rok) {
            if (GetLastError() == ERROR_IO_PENDING) {
                if (WaitForSingleObject(hEv, rem) == WAIT_OBJECT_0) {
                    rok = GetOverlappedResult(h, &ovR, &rd, FALSE);
                } else {
                    CancelIo(h);
                    WaitForSingleObject(hEv, 15);
                    break;
                }
            } else {
                break;
            }
        }
        if (!rok || rd < 7) continue;
        if (rx[0] != kHidppShortReport && rx[0] != kHidppLongReport) continue;
        if (rx[1] != devIdx) continue;

        // HID++ 1.0 or 2.0 error report -> abort immediately (empty receiver slot or unsupported)
        if (rx[2] == 0x8F || rx[2] == 0xFF) {
            return false;
        }

        if (rx[2] == featIdx && (rx[3] & 0x0F) == kHidppSwId) {
            outResp.assign(rx.begin(), rx.begin() + rd);
            return true;
        }
    }
    return false;
}

uint8_t GetFeatureIndex(HANDLE h, HANDLE hEv, uint8_t reportId, USHORT outLen, USHORT inLen,
                        uint8_t devIdx, uint16_t featureId, int timeoutMs) {
    uint8_t params[2] = {
        static_cast<uint8_t>((featureId >> 8) & 0xFF),
        static_cast<uint8_t>(featureId & 0xFF)
    };
    std::vector<uint8_t> resp;
    if (!HidppTransact(h, hEv, reportId, outLen, inLen, devIdx, 0x00, 0x00, params, 2, timeoutMs, resp)) {
        return 0;
    }
    if (resp.size() >= 5) {
        return resp[4];
    }
    return 0;
}

DeviceCategory MapLogitechDeviceType(uint8_t devType, const std::wstring& fallbackName) {
    switch (devType) {
    case 0: return DeviceCategory::Keyboard;
    case 2: return DeviceCategory::Keyboard; // Numpad
    case 3: return DeviceCategory::Mouse;
    case 4: return DeviceCategory::Mouse;    // Touchpad
    case 5: return DeviceCategory::Mouse;    // Trackball
    case 8: return DeviceCategory::Headphones;
    default: break;
    }
    std::wstring low = BtToLowerW(fallbackName);
    if (low.find(L"keyboard") != std::wstring::npos || low.find(L"keys") != std::wstring::npos)
        return DeviceCategory::Keyboard;
    if (low.find(L"headset") != std::wstring::npos || low.find(L"pro x") != std::wstring::npos)
        return DeviceCategory::Headphones;
    return DeviceCategory::Mouse;
}

bool QueryHidppDevice(HANDLE h, HANDLE hEv, uint8_t reportId, USHORT outLen, USHORT inLen,
                      USHORT pid, const std::wstring& hidProduct, uint8_t devIdx, int timeoutMs,
                      BatteryDevice& outDev) {
    // Try Feature 0x1004 (Unified Battery) first, then Feature 0x1000 (Battery Status)
    int pct = -1;
    bool charging = false;

    uint8_t feat1004 = GetFeatureIndex(h, hEv, reportId, outLen, inLen, devIdx, 0x1004, timeoutMs);
    if (feat1004 != 0) {
        std::vector<uint8_t> resp;
        // Function 0x01: get_status() -> p[0]=SoC%, p[1]=level, p[2]=charging_status
        if (HidppTransact(h, hEv, reportId, outLen, inLen, devIdx, feat1004, 0x01, nullptr, 0, timeoutMs, resp) &&
            resp.size() >= 7) {
            int soc = resp[4];
            uint8_t chg = resp[6];
            if (soc >= 0 && soc <= 100) {
                pct = soc;
                charging = (chg == 1 || chg == 2 || chg == 4);
            }
        }
    }

    if (pct < 0) {
        uint8_t feat1000 = GetFeatureIndex(h, hEv, reportId, outLen, inLen, devIdx, 0x1000, timeoutMs);
        if (feat1000 != 0) {
            std::vector<uint8_t> resp;
            // Function 0x00: getBatteryLevelStatus() -> p[0]=dischargeLevel%, p[1]=nextLevel, p[2]=status
            if (HidppTransact(h, hEv, reportId, outLen, inLen, devIdx, feat1000, 0x00, nullptr, 0, timeoutMs, resp) &&
                resp.size() >= 7) {
                int lvl = resp[4];
                uint8_t st = resp[6];
                if (lvl >= 0 && lvl <= 100) {
                    pct = lvl;
                    charging = (st == 1 || st == 2 || st == 4);
                }
            }
        }
    }

    if (pct < 0) return false;

    // Optionally resolve exact device name & type via Feature 0x0005 (DeviceNameType)
    std::wstring devName = BtTrimW(hidProduct);
    DeviceCategory cat = DeviceCategory::Mouse;
    uint8_t feat0005 = GetFeatureIndex(h, hEv, reportId, outLen, inLen, devIdx, 0x0005, timeoutMs);
    if (feat0005 != 0) {
        std::vector<uint8_t> resp;
        if (HidppTransact(h, hEv, reportId, outLen, inLen, devIdx, feat0005, 0x00, nullptr, 0, timeoutMs, resp) &&
            resp.size() >= 5) {
            uint8_t nameLen = resp[4];
            if (nameLen > 0 && nameLen <= 48) {
                std::string asciiName;
                asciiName.reserve(nameLen);
                size_t chunkMax = (reportId == kHidppLongReport) ? 16 : 3;
                for (uint8_t off = 0; off < nameLen; off = static_cast<uint8_t>(off + chunkMax)) {
                    uint8_t p[1] = { off };
                    std::vector<uint8_t> chunkResp;
                    if (!HidppTransact(h, hEv, reportId, outLen, inLen, devIdx, feat0005, 0x01, p, 1, timeoutMs, chunkResp)) {
                        break;
                    }
                    for (size_t i = 4; i < chunkResp.size() && asciiName.size() < nameLen; ++i) {
                        if (chunkResp[i] == 0) break;
                        asciiName.push_back(static_cast<char>(chunkResp[i]));
                    }
                }
                if (!asciiName.empty()) {
                    devName.assign(asciiName.begin(), asciiName.end());
                    devName = BtTrimW(devName);
                }
            }
        }
        std::vector<uint8_t> typeResp;
        if (HidppTransact(h, hEv, reportId, outLen, inLen, devIdx, feat0005, 0x02, nullptr, 0, timeoutMs, typeResp) &&
            typeResp.size() >= 5) {
            cat = MapLogitechDeviceType(typeResp[4], devName);
        } else {
            cat = MapLogitechDeviceType(0xFF, devName);
        }
    } else {
        cat = MapLogitechDeviceType(0xFF, devName);
    }

    if (devName.empty()) {
        devName = L"Logitech Device";
    }

    wchar_t idBuf[64];
    swprintf_s(idBuf, L"hidpp:%04x:%04x:%u", kLogitechVid, pid, static_cast<unsigned>(devIdx));
    outDev.id = idBuf;
    outDev.name = devName;
    outDev.displayName = devName;
    outDev.category = cat;
    outDev.percent = pct;
    outDev.isCharging = charging;
    outDev.voltageMv = 0;
    outDev.connected = true;
    outDev.live = true;
    outDev.wired = (devIdx == 0xFF);
    outDev.source = BatterySource::HID;
    outDev.lastSeenTick = GetTickCount64();
    outDev.vid = kLogitechVid;
    outDev.pid = pid;
    outDev.priority = 30;
    return true;
}

} // namespace

void LogitechHidppProvider::Poll(std::vector<BatteryDevice>& outDevices) {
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
        if (lowPath.find(L"046d") == std::wstring::npos) {
            continue;
        }

        HANDLE hMeta = CreateFileW(detail->DevicePath, 0,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hMeta == INVALID_HANDLE_VALUE) continue;

        HIDD_ATTRIBUTES attr = {};
        attr.Size = sizeof(attr);
        PHIDP_PREPARSED_DATA preparsed = nullptr;
        USHORT outLen = 0, inLen = 0, usage = 0;
        std::wstring product;
        bool matched = false;

        if (HidD_GetAttributes(hMeta, &attr) &&
            attr.VendorID == kLogitechVid &&
            HidD_GetPreparsedData(hMeta, &preparsed)) {
            HIDP_CAPS caps = {};
            if (HidP_GetCaps(preparsed, &caps) == HIDP_STATUS_SUCCESS &&
                caps.UsagePage == 0xFF00 &&
                (caps.OutputReportByteLength >= 7)) {
                outLen = caps.OutputReportByteLength;
                inLen = caps.InputReportByteLength;
                usage = caps.Usage;
                wchar_t prodBuf[256] = {};
                HidD_GetProductString(hMeta, prodBuf, sizeof(prodBuf));
                product = prodBuf;
                matched = true;
            }
            HidD_FreePreparsedData(preparsed);
        }
        CloseHandle(hMeta);

        if (!matched) continue;

        // Prefer long report (0x11, 20 bytes) when interface supports it (Usage 0x0002 or len >= 20)
        uint8_t reportId = (outLen >= 20 && usage != 0x0001) ? kHidppLongReport : kHidppShortReport;
        if (reportId == kHidppShortReport && outLen < 7) continue;

        HANDLE h = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;

        HANDLE hEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hEv) {
            CloseHandle(h);
            continue;
        }

        // First probe direct connection (devIdx = 0xFF)
        BatteryDevice directDev;
        if (QueryHidppDevice(h, hEv, reportId, outLen, inLen, attr.ProductID, product, 0xFF, read_timeout_ms_, directDev)) {
            outDevices.push_back(std::move(directDev));
        } else {
            // Receiver (Lightspeed / Bolt / Unifying): probe paired slots 1..6 quickly
            for (uint8_t slot = 1; slot <= 6; ++slot) {
                BatteryDevice slotDev;
                if (QueryHidppDevice(h, hEv, reportId, outLen, inLen, attr.ProductID, product, slot, read_timeout_ms_, slotDev)) {
                    outDevices.push_back(std::move(slotDev));
                }
            }
        }

        CloseHandle(hEv);
        CloseHandle(h);
    }

    SetupDiDestroyDeviceInfoList(hDevInfo);
}
