#include "mouse_hid.h"
#include <setupapi.h>
#include <hidsdi.h>
#include <vector>
#include <string>
#include <algorithm>
#include <cwctype>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "hid.lib")

static std::wstring ToLowerW(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

static bool IsDongleProductName(const std::wstring& prod) {
    std::wstring low = ToLowerW(prod);
    return low.find(L"dongle") != std::wstring::npos ||
           low.find(L"receiver") != std::wstring::npos ||
           low.find(L"2.4g") != std::wstring::npos;
}

static std::wstring TrimW(std::wstring s) {
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    return s;
}

static std::wstring ResolveMouseDisplayName(USHORT vid, USHORT pid, const std::wstring& hidProduct) {
    // Explicit known VID/PID mappings (e.g. ATK Dragonfly A9 Plus)
    if (vid == 0x3554 && pid == 0xF58A) {
        return L"ATK Dragonfly A9 Plus";
    }

    std::wstring cleaned = TrimW(hidProduct);
    if (!cleaned.empty()) {
        // Strip generic receiver suffixes while keeping the actual model name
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
                    std::wstring candidate = TrimW(cleaned.substr(0, cleaned.size() - slen));
                    if (candidate.size() >= 3) {
                        cleaned = candidate;
                    }
                    break;
                }
            }
        }
        // If HID product is purely generic ("2.4G Wireless Receiver" / "USB Receiver"), prefer brand fallback
        std::wstring low = ToLowerW(cleaned);
        if (low != L"2.4g wireless receiver" && low != L"wireless receiver" &&
            low != L"usb receiver" && low != L"gaming mouse" && cleaned.size() >= 2) {
            return cleaned;
        }
    }

    if (vid == 0x3554) return L"ATK / VXE Mouse";
    if (vid == 0x373B) return L"ATK Gaming Mouse";
    return L"Ratón inalámbrico";
}

double GetUserIdleSeconds() {
    LASTINPUTINFO lii = {};
    lii.cbSize = sizeof(lii);
    if (GetLastInputInfo(&lii)) {
        DWORD elapsed = GetTickCount() - lii.dwTime;
        return elapsed / 1000.0;
    }
    return 9999.0;
}

struct HidCandidate {
    std::wstring path;
    std::wstring product;
    USHORT vid = 0;
    USHORT pid = 0;
    USHORT outLen = 17;
    USHORT inLen = 17;
    bool isDongle = true;
    bool exactUsage = false;
};

static bool QuerySingleHidCandidate(const HidCandidate& c, int readTimeoutMs, MousePollResult& outRes) {
    HANDLE h = CreateFileW(c.path.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;

    HANDLE hEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!hEv) {
        CloseHandle(h);
        return false;
    }

    // Flush any stale input reports in kernel queue cleanly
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
        DWORD deadline = GetTickCount() + (DWORD)readTimeoutMs;
        std::vector<uint8_t> rx(inLen, 0);

        for (int attempt = 0; attempt < 4; ++attempt) {
            int rem = (int)(deadline - GetTickCount());
            if (rem <= 0) break;

            std::fill(rx.begin(), rx.end(), static_cast<uint8_t>(0));
            OVERLAPPED ovR = {};
            ovR.hEvent = hEv;
            ResetEvent(hEv);
            DWORD rd = 0;
            BOOL rok = ReadFile(h, rx.data(), inLen, &rd, &ovR);
            if (!rok) {
                if (GetLastError() == ERROR_IO_PENDING) {
                    if (WaitForSingleObject(hEv, (DWORD)rem) == WAIT_OBJECT_0) {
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

            // Byte 2 = status (0x00 = OK), Byte 6 = percentage (strictly 1..100, never accept 0%)
            uint8_t statusByte = rx[2];
            uint8_t pct = rx[6];
            if (statusByte != 0x00 || pct < 1 || pct > 100) continue;

            bool charging = (rx[7] != 0);
            int rawMv = ((int)rx[8] << 8) | (int)rx[9];
            int validMv = (rawMv >= 2500 && rawMv <= 5000) ? rawMv : 0;
            bool wired = charging || (!c.product.empty() && !c.isDongle);

            outRes.status = MousePollStatus::Active;
            outRes.percentage = (int)pct;
            outRes.charging = charging;
            outRes.wired = wired;
            outRes.voltage_mv = validMv;
            outRes.vid = c.vid;
            outRes.pid = c.pid;
            outRes.device_name = ResolveMouseDisplayName(c.vid, c.pid, c.product);
            gotValid = true;
            break;
        }
    }

    CloseHandle(hEv);
    CloseHandle(h);
    return gotValid;
}

MousePollResult QueryAtkMouseBattery(int readTimeoutMs) {
    MousePollResult res;

    GUID hidGuid;
    HidD_GetHidGuid(&hidGuid);
    HDEVINFO hDevInfo = SetupDiGetClassDevsW(&hidGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hDevInfo == INVALID_HANDLE_VALUE)
        return res;

    std::vector<HidCandidate> exact;
    std::vector<HidCandidate> fallback;

    SP_DEVICE_INTERFACE_DATA ifData = {};
    ifData.cbSize = sizeof(ifData);
    std::vector<uint8_t> detailBuf;

    for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(hDevInfo, nullptr, &hidGuid, idx, &ifData); ++idx) {
        DWORD reqSize = 0;
        SetupDiGetDeviceInterfaceDetailW(hDevInfo, &ifData, nullptr, 0, &reqSize, nullptr);
        if (reqSize == 0) continue;

        detailBuf.resize(reqSize);
        auto* detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)detailBuf.data();
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(hDevInfo, &ifData, detail, reqSize, nullptr, nullptr))
            continue;

        // Fast string filter so we never touch unrelated keyboards/mice
        std::wstring lowPath = ToLowerW(detail->DevicePath);
        if (lowPath.find(L"vid_3554") == std::wstring::npos &&
            lowPath.find(L"vid_373b") == std::wstring::npos) {
            continue;
        }

        HANDLE hMeta = CreateFileW(detail->DevicePath, 0,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hMeta == INVALID_HANDLE_VALUE) continue;

        HIDD_ATTRIBUTES attr = {};
        attr.Size = sizeof(attr);
        PHIDP_PREPARSED_DATA preparsed = nullptr;
        if (HidD_GetAttributes(hMeta, &attr) &&
            (attr.VendorID == 0x3554 || attr.VendorID == 0x373B) &&
            HidD_GetPreparsedData(hMeta, &preparsed)) {
            HIDP_CAPS caps = {};
            if (HidP_GetCaps(preparsed, &caps) == HIDP_STATUS_SUCCESS && caps.UsagePage == 0xFF02) {
                wchar_t prodBuf[256] = {};
                HidD_GetProductString(hMeta, prodBuf, sizeof(prodBuf));
                HidCandidate cand;
                cand.path = detail->DevicePath;
                cand.product = prodBuf;
                cand.vid = attr.VendorID;
                cand.pid = attr.ProductID;
                cand.outLen = caps.OutputReportByteLength;
                cand.inLen = caps.InputReportByteLength;
                cand.isDongle = IsDongleProductName(cand.product);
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
        res.status = MousePollStatus::Disconnected;
        return res;
    }

    // Probe wired USB cable interface before 2.4GHz wireless dongle
    std::sort(list.begin(), list.end(), [](const HidCandidate& a, const HidCandidate& b) {
        return (int)a.isDongle < (int)b.isDongle;
    });

    for (const auto& c : list) {
        if (QuerySingleHidCandidate(c, readTimeoutMs, res))
            return res;
    }

    // Dongle/device present, no reply -> mouse is in wireless sleep
    res.status = MousePollStatus::Sleeping;
    res.vid = list[0].vid;
    res.pid = list[0].pid;
    res.device_name = ResolveMouseDisplayName(list[0].vid, list[0].pid, list[0].product);
    return res;
}
