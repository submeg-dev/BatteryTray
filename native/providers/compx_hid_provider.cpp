#include "compx_hid_provider.h"
#include <setupapi.h>
#include <hidsdi.h>
#include <algorithm>
#include <cstdio>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "hid.lib")

namespace {

constexpr USHORT kCompxVids[] = {
    0x3554, // Compx / ATK / VXE / MCHOSE / Zaopin
    0x373B  // ATK / VGN newer series
};

bool IsCompxVid(USHORT vid) {
    for (USHORT v : kCompxVids) {
        if (v == vid) return true;
    }
    return false;
}

bool IsDongleProductName(const std::wstring& prod) {
    std::wstring low = BtToLowerW(prod);
    return low.find(L"dongle") != std::wstring::npos ||
           low.find(L"receiver") != std::wstring::npos ||
           low.find(L"2.4g") != std::wstring::npos;
}

std::wstring ResolveCompxName(USHORT vid, USHORT pid, const std::wstring& hidProduct) {
    if (vid == 0x3554 && pid == 0xF58A) {
        return L"ATK Dragonfly A9 Plus";
    }

    std::wstring cleaned = BtTrimW(hidProduct);
    if (!cleaned.empty()) {
        static const wchar_t* kStripSuffixes[] = {
            L" 2.4G Wireless Receiver",
            L" Wireless Receiver",
            L" 2.4G Receiver",
            L" 2.4G Dongle",
            L" 8K Dongle",
            L" Dongle",
            L" Receiver"
        };
        for (const wchar_t* suf : kStripSuffixes) {
            size_t slen = wcslen(suf);
            if (cleaned.size() > slen) {
                std::wstring tail = cleaned.substr(cleaned.size() - slen);
                if (_wcsicmp(tail.c_str(), suf) == 0) {
                    std::wstring candidate = BtTrimW(cleaned.substr(0, cleaned.size() - slen));
                    if (candidate.size() >= 3) {
                        cleaned = candidate;
                    }
                    break;
                }
            }
        }
        if (!cleaned.empty()) {
            return cleaned;
        }
    }

    if (vid == 0x3554) return L"ATK / VXE Mouse";
    if (vid == 0x373B) return L"ATK Gaming Mouse";
    return L"Ratón inalámbrico";
}

struct CompxCandidate {
    std::wstring path;
    std::wstring product;
    USHORT vid = 0;
    USHORT pid = 0;
    USHORT outLen = 17;
    USHORT inLen = 17;
    bool isDongle = true;
    bool isBle = false;
    bool exactUsage = false;
};

bool QuerySingleCompxCandidate(const CompxCandidate& c, int readTimeoutMs, BatteryDevice& outDev) {
    HANDLE h = CreateFileW(c.path.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    HANDLE hEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!hEv) {
        CloseHandle(h);
        return false;
    }

    HidD_FlushQueue(h);

    USHORT outLen = (c.outLen >= 17) ? c.outLen : 17;
    USHORT inLen = (c.inLen >= 17) ? c.inLen : 64;

    // 17-byte Compx/ATK battery query: 08 04 00*14 49 (sum & 0xFF == 0x55)
    std::vector<uint8_t> tx(outLen, 0);
    tx[0] = 0x08;
    tx[1] = 0x04;
    tx[16] = 0x49;

    OVERLAPPED ovW = {};
    ovW.hEvent = hEv;
    DWORD written = 0;
    BOOL wok = WriteFile(h, tx.data(), outLen, &written, &ovW);
    if (!wok && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(hEv, 180) == WAIT_OBJECT_0) {
            wok = GetOverlappedResult(h, &ovW, &written, FALSE);
        } else {
            CancelIo(h);
            WaitForSingleObject(hEv, 20);
        }
    }

    bool gotValid = false;
    if (wok && written >= 17) {
        ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(readTimeoutMs);
        std::vector<uint8_t> rx(inLen, 0);

        for (int attempt = 0; attempt < 4; ++attempt) {
            ULONGLONG now = GetTickCount64();
            if (now >= deadline) break;
            DWORD rem = static_cast<DWORD>(deadline - now);

            std::fill(rx.begin(), rx.end(), static_cast<uint8_t>(0));
            OVERLAPPED ovR = {};
            ovR.hEvent = hEv;
            ResetEvent(hEv);
            DWORD rd = 0;
            BOOL rok = ReadFile(h, rx.data(), inLen, &rd, &ovR);
            if (!rok) {
                if (GetLastError() == ERROR_IO_PENDING) {
                    if (WaitForSingleObject(hEv, rem) == WAIT_OBJECT_0) {
                        rok = GetOverlappedResult(h, &ovR, &rd, FALSE);
                    } else {
                        CancelIo(h);
                        WaitForSingleObject(hEv, 20);
                        break;
                    }
                } else {
                    break;
                }
            }

            if (!rok || rd < 17) continue;
            if (rx[0] != 0x08 || rx[1] != 0x04) continue;

            uint32_t sum = 0;
            for (int i = 0; i < 17; ++i) sum += rx[i];
            if ((sum & 0xFF) != 0x55) continue;

            uint8_t statusByte = rx[2];
            uint8_t pct = rx[6];
            if (statusByte != 0x00 || pct < 1 || pct > 100) continue;

            bool charging = (rx[7] != 0);
            int rawMv = (static_cast<int>(rx[8]) << 8) | static_cast<int>(rx[9]);
            int validMv = (rawMv >= 2500 && rawMv <= 5000) ? rawMv : 0;
            bool wired = charging || (!c.isBle && !c.product.empty() && !c.isDongle);

            wchar_t idBuf[64];
            swprintf_s(idBuf, L"hid:%04x:%04x", c.vid, c.pid);
            outDev.id = idBuf;
            outDev.name = ResolveCompxName(c.vid, c.pid, c.product);
            outDev.displayName = outDev.name;
            outDev.category = DeviceCategory::Mouse;
            outDev.percent = static_cast<int>(pct);
            outDev.isCharging = charging;
            outDev.voltageMv = validMv;
            outDev.connected = true;
            outDev.live = true;
            outDev.wired = wired;
            outDev.sleeping = false;
            outDev.source = c.isBle ? BatterySource::BLE : BatterySource::HID;
            outDev.lastSeenTick = GetTickCount64();
            outDev.vid = c.vid;
            outDev.pid = c.pid;
            outDev.priority = 40;
            gotValid = true;
            break;
        }
    }

    CloseHandle(hEv);
    CloseHandle(h);
    return gotValid;
}

} // namespace

void CompxHidProvider::Poll(std::vector<BatteryDevice>& outDevices) {
    GUID hidGuid = {};
    HidD_GetHidGuid(&hidGuid);
    HDEVINFO hDevInfo = SetupDiGetClassDevsW(&hidGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hDevInfo == INVALID_HANDLE_VALUE) {
        return;
    }

    std::vector<CompxCandidate> exact;
    std::vector<CompxCandidate> fallback;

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

        // Fast string filter (covers USB vid_3554, dongle, and BLE-HID vid&023554)
        std::wstring lowPath = BtToLowerW(detail->DevicePath);
        if (lowPath.find(L"3554") == std::wstring::npos &&
            lowPath.find(L"373b") == std::wstring::npos) {
            continue;
        }

        HANDLE hMeta = CreateFileW(detail->DevicePath, 0,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hMeta == INVALID_HANDLE_VALUE) continue;

        HIDD_ATTRIBUTES attr = {};
        attr.Size = sizeof(attr);
        PHIDP_PREPARSED_DATA preparsed = nullptr;
        if (HidD_GetAttributes(hMeta, &attr) &&
            IsCompxVid(attr.VendorID) &&
            HidD_GetPreparsedData(hMeta, &preparsed)) {
            HIDP_CAPS caps = {};
            if (HidP_GetCaps(preparsed, &caps) == HIDP_STATUS_SUCCESS && caps.UsagePage == 0xFF02) {
                wchar_t prodBuf[256] = {};
                HidD_GetProductString(hMeta, prodBuf, sizeof(prodBuf));
                CompxCandidate cand;
                cand.path = detail->DevicePath;
                cand.product = prodBuf;
                cand.vid = attr.VendorID;
                cand.pid = attr.ProductID;
                cand.outLen = caps.OutputReportByteLength;
                cand.inLen = caps.InputReportByteLength;
                cand.isBle = (lowPath.find(L"bthle") != std::wstring::npos);
                cand.isDongle = !cand.isBle && IsDongleProductName(cand.product);
                cand.exactUsage = (caps.Usage == 0x0002);

                if (cand.exactUsage) exact.push_back(std::move(cand));
                else fallback.push_back(std::move(cand));
            }
            HidD_FreePreparsedData(preparsed);
        }
        CloseHandle(hMeta);
    }
    SetupDiDestroyDeviceInfoList(hDevInfo);

    auto& list = !exact.empty() ? exact : fallback;
    if (list.empty()) {
        return;
    }

    // Probe wired USB interface before 2.4GHz wireless dongle and BLE-HID
    std::sort(list.begin(), list.end(), [](const CompxCandidate& a, const CompxCandidate& b) {
        int rankA = a.isBle ? 2 : (a.isDongle ? 1 : 0);
        int rankB = b.isBle ? 2 : (b.isDongle ? 1 : 0);
        return rankA < rankB;
    });

    for (const auto& c : list) {
        BatteryDevice dev;
        if (QuerySingleCompxCandidate(c, read_timeout_ms_, dev)) {
            outDevices.push_back(std::move(dev));
            return;
        }
    }

    // Dongle/device present, no reply -> mouse is in wireless sleep
    const auto& first = list[0];
    BatteryDevice sleepDev;
    wchar_t idBuf[64];
    swprintf_s(idBuf, L"hid:%04x:%04x", first.vid, first.pid);
    sleepDev.id = idBuf;
    sleepDev.name = ResolveCompxName(first.vid, first.pid, first.product);
    sleepDev.displayName = sleepDev.name;
    sleepDev.category = DeviceCategory::Mouse;
    sleepDev.percent = -1;
    sleepDev.isCharging = false;
    sleepDev.voltageMv = 0;
    sleepDev.connected = true;
    sleepDev.live = false;
    sleepDev.wired = false;
    sleepDev.sleeping = true;
    sleepDev.source = first.isBle ? BatterySource::BLE : BatterySource::HID;
    sleepDev.lastSeenTick = GetTickCount64();
    sleepDev.vid = first.vid;
    sleepDev.pid = first.pid;
    sleepDev.priority = 40;
    outDevices.push_back(std::move(sleepDev));
}
