#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2bth.h>
#include <windows.h>
#include <initguid.h>
#include <setupapi.h>
#include <devpkey.h>
#include "oppo_bt.h"
#include <vector>
#include <string>
#include <ctime>
#include <cwctype>
#include <cwchar>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "setupapi.lib")

// OPPO Enco Link / HeyMelody OPOv1 RFCOMM UUID: {0000079A-D102-11E1-9B23-00025B00A5A5}
DEFINE_GUID(GUID_OPPO_ENCO_LINK_SVC,
    0x0000079A, 0xD102, 0x11E1, 0x9B, 0x23, 0x00, 0x02, 0x5B, 0x00, 0xA5, 0xA5);

// Google Fast Pair Message Stream RFCOMM UUID: {DF21FE2C-2515-4FDB-8886-F12C4D67927C}
DEFINE_GUID(GUID_GOOGLE_FAST_PAIR_SVC,
    0xDF21FE2C, 0x2515, 0x4FDB, 0x88, 0x86, 0xF1, 0x2C, 0x4D, 0x67, 0x92, 0x7C);

// SetupAPI Bluetooth property keys
DEFINE_DEVPROPKEY(PKEY_BT_BatteryLevel, 0x104EA319, 0x6EE2, 0x4701, 0xBD, 0x47, 0x8D, 0xDB, 0xF4, 0x25, 0xBB, 0xE5, 2);
DEFINE_DEVPROPKEY(PKEY_BT_IsConnected,  0x83DA6326, 0x97A6, 0x4088, 0x94, 0x53, 0xA1, 0x92, 0x3F, 0x57, 0x3B, 0x29, 15);
DEFINE_DEVPROPKEY(PKEY_BT_DevAddress,   0x2BD67D8B, 0x8BEB, 0x48D5, 0x87, 0xE0, 0x6C, 0xDA, 0x34, 0x28, 0x04, 0x0A, 1);

static bool IsOppoFamilyText(const wchar_t* s) {
    if (!s || !s[0]) return false;
    std::wstring low(s);
    for (auto& ch : low) ch = static_cast<wchar_t>(towlower(ch));
    return low.find(L"oppo") != std::wstring::npos ||
           low.find(L"enco") != std::wstring::npos ||
           low.find(L"oneplus") != std::wstring::npos ||
           low.find(L"heymelody") != std::wstring::npos;
}

static std::wstring CleanBtName(std::wstring s) {
    static const wchar_t* kSuffixes[] = {
        L" Hands-Free AG Audio",
        L" Hands-Free AG",
        L" Hands-Free",
        L" Stereo",
        L" Avrcp Transport",
        L" Transporte AVRCP"
    };
    for (const wchar_t* suf : kSuffixes) {
        size_t slen = wcslen(suf);
        if (s.size() > slen) {
            std::wstring tail = s.substr(s.size() - slen);
            bool match = (_wcsicmp(tail.c_str(), suf) == 0);
            if (match) {
                s.resize(s.size() - slen);
                break;
            }
        }
    }
    return s;
}

static uint64_t ExtractMacFromInstanceId(const wchar_t* instId) {
    if (!instId) return 0;
    // Match DEV_XXXXXXXXXXXX or &XXXXXXXXXXXX_C00000000
    const wchar_t* devTag = wcsstr(instId, L"DEV_");
    if (devTag && wcslen(devTag) >= 16) {
        wchar_t hex[13] = {};
        wcsncpy_s(hex, devTag + 4, 12);
        uint64_t v = wcstoull(hex, nullptr, 16);
        if (v != 0) return v;
    }
    const wchar_t* cTag = wcsstr(instId, L"_C00000000");
    if (cTag && (cTag - instId) >= 12) {
        wchar_t hex[13] = {};
        wcsncpy_s(hex, cTag - 12, 12);
        uint64_t v = wcstoull(hex, nullptr, 16);
        if (v != 0) return v;
    }
    return 0;
}

static SOCKET ConnectRfcommWithTimeout(uint64_t mac, const GUID& serviceGuid, int timeoutMs, HANDLE stopEvent) {
    if (stopEvent && WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0) return INVALID_SOCKET;

    SOCKET s = socket(AF_BTH, SOCK_STREAM, BTHPROTO_RFCOMM);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    u_long nonBlocking = 1;
    ioctlsocket(s, FIONBIO, &nonBlocking);

    SOCKADDR_BTH sa = {};
    sa.addressFamily = AF_BTH;
    sa.btAddr = (BTH_ADDR)mac;
    sa.serviceClassId = serviceGuid;
    sa.port = BT_PORT_ANY;

    int rc = connect(s, (sockaddr*)&sa, sizeof(sa));
    if (rc != 0) {
        int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) {
            closesocket(s);
            return INVALID_SOCKET;
        }

        DWORD startTick = GetTickCount();
        bool connected = false;
        while (true) {
            if (stopEvent && WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0) {
                closesocket(s);
                return INVALID_SOCKET;
            }
            int elapsed = static_cast<int>(GetTickCount() - startTick);
            int rem = timeoutMs - elapsed;
            if (rem <= 0) {
                closesocket(s);
                return INVALID_SOCKET;
            }
            int sliceMs = (rem < 80) ? rem : 80;

            fd_set wfds, efds;
            FD_ZERO(&wfds);
            FD_ZERO(&efds);
            FD_SET(s, &wfds);
            FD_SET(s, &efds);
            timeval tv;
            tv.tv_sec = sliceMs / 1000;
            tv.tv_usec = (sliceMs % 1000) * 1000;

            int sel = select(0, nullptr, &wfds, &efds, &tv);
            if (sel < 0 || FD_ISSET(s, &efds)) {
                closesocket(s);
                return INVALID_SOCKET;
            }
            if (sel > 0 && FD_ISSET(s, &wfds)) {
                connected = true;
                break;
            }
        }
        if (!connected) {
            closesocket(s);
            return INVALID_SOCKET;
        }

        int soErr = 0;
        int optLen = sizeof(soErr);
        getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&soErr, &optLen);
        if (soErr != 0) {
            closesocket(s);
            return INVALID_SOCKET;
        }
    }

    nonBlocking = 0;
    ioctlsocket(s, FIONBIO, &nonBlocking);
    return s;
}

OppoBtMonitor::OppoBtMonitor() {
    InitializeCriticalSection(&cs_);
}

OppoBtMonitor::~OppoBtMonitor() {
    CloseEncoLink();
    if (thread_) {
        CloseHandle(thread_);
        thread_ = nullptr;
    }
    if (stop_event_) { CloseHandle(stop_event_); stop_event_ = nullptr; }
    if (wake_event_) { CloseHandle(wake_event_); wake_event_ = nullptr; }
    DeleteCriticalSection(&cs_);
}

void OppoBtMonitor::Start(HWND notifyHwnd, const PersistedConfig& initialCfg) {
    EnterCriticalSection(&cs_);
    notify_hwnd_ = notifyHwnd;
    if (initialCfg.bt_mac_addr != 0) target_mac_ = initialCfg.bt_mac_addr;
    if (initialCfg.last_bt_name[0] != L'\0') {
        wcscpy_s(device_name_, initialCfg.last_bt_name);
        bt_is_oppo_ = IsOppoFamilyText(device_name_);
    }
    left_.pct = initialCfg.last_left_pct;
    left_.live = false;
    right_.pct = initialCfg.last_right_pct;
    right_.live = false;
    case_.pct = initialCfg.last_case_pct;
    case_.live = false;
    case_lid_open_ = false;
    initial_scan_done_ = false;
    case_recheck_until_tick_ = 0;
    last_notified_ = {};
    LeaveCriticalSection(&cs_);

    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    wake_event_ = CreateEventW(nullptr, FALSE, TRUE, nullptr); // initially signaled for instant startup read
    // Keep OppoBtMonitor alive via shared_ptr until WorkerLoop exits, so Stop() never blocks UI > 100ms
    // and can never use-after-free cs_ or events even if a Bluetooth kernel call is slow.
    auto* selfRef = new std::shared_ptr<OppoBtMonitor>(shared_from_this());
    // Small 64 KB stack size to minimize private memory footprint
    thread_ = CreateThread(nullptr, 65536, &OppoBtMonitor::WorkerThreadProc, selfRef, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!thread_) {
        delete selfRef;
    }
}

void OppoBtMonitor::Stop() {
    EnterCriticalSection(&cs_);
    notify_hwnd_ = nullptr;
    LeaveCriticalSection(&cs_);

    if (stop_event_) SetEvent(stop_event_);
    if (wake_event_) SetEvent(wake_event_);
    CloseEncoLink();
    if (thread_) {
        // Wait briefly for clean exit without blocking the UI thread; if a Bluetooth kernel call
        // is still unwinding, the worker thread's own shared_ptr keeps this object safely alive.
        WaitForSingleObject(thread_, 100);
        CloseHandle(thread_);
        thread_ = nullptr;
    }
}

void OppoBtMonitor::RequestImmediatePoll() {
    if (wake_event_) SetEvent(wake_event_);
}

void OppoBtMonitor::ReadState(BatterySnapshot& snap) {
    EnterCriticalSection(&cs_);
    snap.left_bud = left_;
    snap.right_bud = right_;
    snap.case_box = case_;
    // v1.0 faithful rule: case_.live is driven strictly by live 0x0106 case reporting (1..100 != 0xFF)
    bool caseActive = case_.live && (case_.pct >= 1 && case_.pct <= 100) &&
                      (case_lid_open_ || case_.charging);
    snap.case_box.live = caseActive;
    snap.bt_found = bt_found_;
    snap.bt_connected = bt_connected_;
    snap.bt_rfcomm_live = rfcomm_live_;
    snap.bt_is_tws_split = bt_is_oppo_ || rfcomm_live_;
    snap.case_lid_open = caseActive && case_lid_open_;
    snap.bt_fallback_pct = fallback_pct_;
    wcscpy_s(snap.bt_name, device_name_);
    snap.last_bt_time = last_update_time_;
    LeaveCriticalSection(&cs_);
}

uint64_t OppoBtMonitor::GetDiscoveredMac() const {
    EnterCriticalSection(&cs_);
    uint64_t mac = target_mac_;
    LeaveCriticalSection(&cs_);
    return mac;
}

bool OppoBtMonitor::IsInitialScanDone() const {
    EnterCriticalSection(&cs_);
    bool done = initial_scan_done_;
    LeaveCriticalSection(&cs_);
    return done;
}

bool OppoBtMonitor::IsOppoSessionActive() const {
    EnterCriticalSection(&cs_);
    bool active = (bt_found_ && (bt_is_oppo_ || rfcomm_live_) && (bt_connected_ || rfcomm_live_)) ||
                  (!initial_scan_done_ && bt_is_oppo_);
    LeaveCriticalSection(&cs_);
    return active;
}

static bool SameRingState(const RingItemState& a, const RingItemState& b) {
    return a.pct == b.pct &&
           a.charging == b.charging &&
           a.live == b.live &&
           a.in_ear == b.in_ear &&
           a.out_of_case == b.out_of_case;
}

void OppoBtMonitor::NotifyUiIfChanged(bool force) {
    HWND hwnd = nullptr;
    bool shouldPost = false;

    EnterCriticalSection(&cs_);
    hwnd = notify_hwnd_;
    if (hwnd) {
        if (force || !last_notified_.valid ||
            last_notified_.connected != bt_connected_ ||
            last_notified_.rfcomm_live != rfcomm_live_ ||
            last_notified_.lid_open != case_lid_open_ ||
            !SameRingState(last_notified_.left, left_) ||
            !SameRingState(last_notified_.right, right_) ||
            !SameRingState(last_notified_.case_box, case_)) {
            last_notified_.valid = true;
            last_notified_.connected = bt_connected_;
            last_notified_.rfcomm_live = rfcomm_live_;
            last_notified_.lid_open = case_lid_open_;
            last_notified_.left = left_;
            last_notified_.right = right_;
            last_notified_.case_box = case_;
            shouldPost = true;
        }
    }
    LeaveCriticalSection(&cs_);

    if (shouldPost && hwnd) {
        PostMessageW(hwnd, WM_APP_BT_UPDATED, 0, 0);
    }
}

SetupApiBtInfo OppoBtMonitor::QuerySetupApi() {
    SetupApiBtInfo best;
    HDEVINFO hDev = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES);
    if (hDev == INVALID_HANDLE_VALUE) return best;

    struct ContainerAcc {
        GUID cid = {};
        std::wstring cleanName;
        std::wstring exactName;
        int battery = -1;
        bool devConnected = false;
        bool audioActive = false;
        bool isOppo = false;
        uint64_t mac = 0;
    };
    std::vector<ContainerAcc> list;

    SP_DEVINFO_DATA devInfo = {};
    devInfo.cbSize = sizeof(devInfo);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(hDev, i, &devInfo); ++i) {
        DEVPROPTYPE pt = 0;
        DWORD req = 0;
        wchar_t instId[512] = {};
        if (!SetupDiGetDevicePropertyW(hDev, &devInfo, &DEVPKEY_Device_InstanceId, &pt, (PBYTE)instId, sizeof(instId), &req, 0))
            continue;

        if (_wcsnicmp(instId, L"BTHENUM\\", 8) != 0 &&
            _wcsnicmp(instId, L"BTHLE\\", 6) != 0 &&
            _wcsnicmp(instId, L"BTHLEDEVICE\\", 12) != 0 &&
            _wcsnicmp(instId, L"SWD\\MMDEVAPI\\", 13) != 0) {
            continue;
        }

        GUID cid = {};
        if (!SetupDiGetDevicePropertyW(hDev, &devInfo, &DEVPKEY_Device_ContainerId, &pt, (PBYTE)&cid, sizeof(cid), &req, 0))
            continue;

        ContainerAcc* acc = nullptr;
        for (auto& item : list) {
            if (IsEqualGUID(item.cid, cid)) { acc = &item; break; }
        }
        if (!acc) {
            list.push_back({});
            acc = &list.back();
            acc->cid = cid;
        }

        uint64_t parsedMac = ExtractMacFromInstanceId(instId);
        if (parsedMac != 0 && acc->mac == 0) acc->mac = parsedMac;

        wchar_t addrStr[64] = {};
        if (acc->mac == 0 && SetupDiGetDevicePropertyW(hDev, &devInfo, &PKEY_BT_DevAddress, &pt, (PBYTE)addrStr, sizeof(addrStr), &req, 0)) {
            uint64_t m = wcstoull(addrStr, nullptr, 16);
            if (m != 0) acc->mac = m;
        }

        BYTE present = 0;
        SetupDiGetDevicePropertyW(hDev, &devInfo, &DEVPKEY_Device_IsPresent, &pt, &present, sizeof(present), &req, 0);
        BYTE conn = 0;
        SetupDiGetDevicePropertyW(hDev, &devInfo, &PKEY_BT_IsConnected, &pt, &conn, sizeof(conn), &req, 0);

        wchar_t fname[256] = {};
        if (!SetupDiGetDevicePropertyW(hDev, &devInfo, &DEVPKEY_Device_FriendlyName, &pt, (PBYTE)fname, sizeof(fname), &req, 0)) {
            SetupDiGetDevicePropertyW(hDev, &devInfo, &DEVPKEY_NAME, &pt, (PBYTE)fname, sizeof(fname), &req, 0);
        }

        wchar_t cls[64] = {};
        SetupDiGetDevicePropertyW(hDev, &devInfo, &DEVPKEY_Device_Class, &pt, (PBYTE)cls, sizeof(cls), &req, 0);

        BYTE bat = 255;
        if (SetupDiGetDevicePropertyW(hDev, &devInfo, &PKEY_BT_BatteryLevel, &pt, &bat, sizeof(bat), &req, 0) &&
            pt == DEVPROP_TYPE_BYTE && bat <= 100) {
            if (acc->battery < 0 || present) acc->battery = (int)bat;
            if (fname[0] && acc->cleanName.empty()) acc->cleanName = CleanBtName(fname);
        }

        if (_wcsicmp(cls, L"Bluetooth") == 0 && (_wcsnicmp(instId, L"BTHENUM\\DEV_", 12) == 0 || _wcsnicmp(instId, L"BTHLE\\DEV_", 10) == 0)) {
            if (fname[0]) acc->exactName = fname;
            if (present && conn) acc->devConnected = true;
        } else if (_wcsicmp(cls, L"AudioEndpoint") == 0 || _wcsnicmp(instId, L"SWD\\MMDEVAPI\\", 13) == 0) {
            if (present && conn) acc->audioActive = true;
        }

        if (wcsstr(instId, L"0000079A-D102-11E1-9B23-00025B00A5A5") != nullptr ||
            wcsstr(instId, L"0000079a-d102-11e1-9b23-00025b00a5a5") != nullptr ||
            IsOppoFamilyText(fname)) {
            acc->isOppo = true;
        }
    }
    SetupDiDestroyDeviceInfoList(hDev);

    // Prioritize OPPO / target MAC device first, then any connected audio device with battery
    const ContainerAcc* chosen = nullptr;
    for (const auto& c : list) {
        if ((target_mac_ != 0 && c.mac == target_mac_) || c.isOppo) {
            chosen = &c;
            if (c.devConnected || c.audioActive) break;
        }
    }
    if (!chosen) {
        for (const auto& c : list) {
            if ((c.devConnected || c.audioActive) && c.battery >= 0) {
                chosen = &c;
                break;
            }
        }
    }
    if (!chosen) {
        for (const auto& c : list) {
            if (c.battery >= 0) { chosen = &c; break; }
        }
    }

    if (chosen) {
        best.found = true;
        best.connected = (chosen->devConnected || chosen->audioActive);
        best.is_oppo = chosen->isOppo;
        best.battery = chosen->battery;
        best.mac_addr = chosen->mac ? chosen->mac : target_mac_;
        std::wstring nm = !chosen->exactName.empty() ? chosen->exactName :
                          (!chosen->cleanName.empty() ? chosen->cleanName : L"Bluetooth Audio");
        wcsncpy_s(best.name, nm.c_str(), _TRUNCATE);
    }
    return best;
}

void OppoBtMonitor::CloseEncoLink() {
    EnterCriticalSection(&cs_);
    SOCKET s = (SOCKET)sock_;
    sock_ = (uintptr_t)INVALID_SOCKET;
    rfcomm_live_ = false;
    case_lid_open_ = false;
    case_.live = false;
    case_.charging = false;
    LeaveCriticalSection(&cs_);

    if (s != INVALID_SOCKET) {
        shutdown(s, SD_BOTH);
        closesocket(s);
    }
}

bool OppoBtMonitor::SendOpoFrame(uint16_t cmd, uint8_t seq, const uint8_t* payload, uint16_t plen) {
    EnterCriticalSection(&cs_);
    SOCKET s = (SOCKET)sock_;
    LeaveCriticalSection(&cs_);
    if (s == INVALID_SOCKET) return false;

    uint8_t frame[256];
    if (plen > 240) return false;
    uint16_t totalLen = 7 + plen;
    int pos = 0;
    frame[pos++] = 0xAA;
    if (totalLen < 128) {
        frame[pos++] = (uint8_t)totalLen;
    } else {
        frame[pos++] = (uint8_t)((totalLen & 0x7F) | 0x80);
        frame[pos++] = (uint8_t)(totalLen >> 7);
    }
    frame[pos++] = 0x00;
    frame[pos++] = 0x00;
    frame[pos++] = (uint8_t)(cmd & 0xFF);
    frame[pos++] = (uint8_t)(cmd >> 8);
    frame[pos++] = seq;
    frame[pos++] = (uint8_t)(plen & 0xFF);
    frame[pos++] = (uint8_t)(plen >> 8);
    for (uint16_t i = 0; i < plen; ++i) frame[pos++] = payload[i];

    int sent = send(s, (const char*)frame, pos, 0);
    return sent == pos;
}

void OppoBtMonitor::ParseOpoBatteryPayload(const uint8_t* p, int len) {
    if (len < 1) return;
    int offset = 0;
    if (p[0] == 0x00 && len >= 2 && p[1] >= 1 && p[1] <= 3) offset = 1;
    int count = p[offset];
    if (count < 0) return;

    bool seenL = false, seenR = false, seenC = false;
    int lPct = -1, rPct = -1, cPct = -1;
    bool lChg = false, rChg = false, cChg = false;

    int idx = offset + 1;
    for (int i = 0; i < count && idx + 1 < len; ++i, idx += 2) {
        uint8_t part = p[idx];
        uint8_t raw = p[idx + 1];
        if (raw == 0xFF) continue;
        int lvl = raw & 0x7F;
        bool chg = (raw & 0x80) != 0;
        // Level 0 or 0x7F (127) in OPOv1 means offline / closed lid -> preserve last cached value
        if (lvl < 1 || lvl > 100) continue;

        if (part == 1) { seenL = true; lPct = lvl; lChg = chg; }
        else if (part == 2) { seenR = true; rPct = lvl; rChg = chg; }
        else if (part == 3) { seenC = true; cPct = lvl; cChg = chg; }
    }

    EnterCriticalSection(&cs_);
    rfcomm_live_ = true;
    GetLocalTime(&last_update_time_);

    if (seenL) { left_.pct = lPct; left_.charging = lChg; left_.live = true; }
    else       { left_.live = false; left_.charging = false; }

    if (seenR) { right_.pct = rPct; right_.charging = rChg; right_.live = true; }
    else       { right_.live = false; right_.charging = false; }

    // OPOv1 case battery detection:
    // 0x0106 includes part 3 (1..100 != 0xFF) only while the case lid is open or actively charging;
    // when the lid closes, 0x0106 omits part 3 (e.g. 00 01 02 64) or reports 0x00/0x7F/0xFF.
    if (seenC) {
        case_.pct = cPct;
        case_.charging = cChg;
        case_.live = true;
        case_lid_open_ = true;
    } else {
        case_.live = false;
        case_.charging = false;
        case_lid_open_ = false;
    }
    LeaveCriticalSection(&cs_);
}

void OppoBtMonitor::ParseOpoWearPayload(const uint8_t* p, int len) {
    if (len < 1) return;
    int offset = 0;
    if (p[0] == 0x00 && len >= 2 && p[1] >= 1 && p[1] <= 3) offset = 1;
    int count = p[offset];
    if (count <= 0) return;

    // Update L/R earbud wearing & in-case state.
    // Never derive case_lid_open_ from part 3 of 0x0109: some OPOv1 firmware reports
    // `00 03 01 00 02 07 03 04` (part 3 == 0x04) even while the lid is closed.
    EnterCriticalSection(&cs_);
    int idx = offset + 1;
    for (int i = 0; i < count && idx + 1 < len; ++i, idx += 2) {
        uint8_t part = p[idx];
        uint8_t st = p[idx + 1] & 0x07;
        bool outCase = (st & 0x01) != 0;
        bool inEar   = (st & 0x02) != 0;

        if (part == 1) {
            left_.out_of_case = outCase;
            left_.in_ear = inEar;
            if ((st & 0x05) == 0) {
                left_.live = false;
                left_.charging = false;
            }
        } else if (part == 2) {
            right_.out_of_case = outCase;
            right_.in_ear = inEar;
            if ((st & 0x05) == 0) {
                right_.live = false;
                right_.charging = false;
            }
        }
    }
    LeaveCriticalSection(&cs_);
}

void OppoBtMonitor::HandleOpoFrame(uint16_t cmd, uint8_t seq, const uint8_t* pay, uint16_t avail) {
    if (cmd == 0x0500) {
        // Firmware time sync request; reply immediately so buds never reset the RFCOMM session
        uint32_t now = (uint32_t)time(nullptr);
        uint8_t ans[5] = {
            0x00,
            (uint8_t)(now & 0xFF),
            (uint8_t)((now >> 8) & 0xFF),
            (uint8_t)((now >> 16) & 0xFF),
            (uint8_t)((now >> 24) & 0xFF)
        };
        SendOpoFrame(0x8500, seq, ans, 5);
    } else if (cmd == 0x050C) {
        uint8_t ans[3] = { 0x00, 0x01, 0x00 };
        SendOpoFrame(0x850C, seq, ans, 3);
    } else if (cmd == 0x051C) {
        uint8_t ans[3] = { 0x00, 0x00, 0x00 };
        SendOpoFrame(0x851C, seq, ans, 3);
    } else if (cmd == 0x051D) {
        uint8_t ans[1] = { 0x01 };
        SendOpoFrame(0x851D, seq, ans, 1);
    } else if (cmd == 0x8106 && avail >= 2 && pay[0] == 0x00) {
        ParseOpoBatteryPayload(pay + 1, avail - 1);
        NotifyUiIfChanged();
    } else if (cmd == 0x8109 && avail >= 2) {
        ParseOpoWearPayload(pay, avail);
        NotifyUiIfChanged();
    } else if (cmd == 0x0204 && avail >= 2) {
        uint8_t ev = pay[0];
        if (ev == 0x01) {
            ParseOpoBatteryPayload(pay + 1, avail - 1);
            NotifyUiIfChanged();
        } else if (ev == 0x02) {
            ParseOpoWearPayload(pay + 1, avail - 1);
            EnterCriticalSection(&cs_);
            case_recheck_until_tick_ = GetTickCount64() + 2200;
            LeaveCriticalSection(&cs_);
            // Query 0x0106 immediately AND re-verify ~700ms later once case PLC powers down after lid close
            SendOpoFrame(0x0106, 0xF0, nullptr, 0);
            NotifyUiIfChanged();
        } else if (ev == 0xF2) {
            uint8_t ans[2] = { 0x00, 0xF2 };
            SendOpoFrame(0x8204, seq, ans, 2);
        }
    } else if (cmd == 0x8202 && avail >= 3 && pay[0] == 0x00) {
        uint8_t ev = pay[1];
        if (ev == 0x01) {
            ParseOpoBatteryPayload(pay + 2, avail - 2);
            NotifyUiIfChanged();
        } else if (ev == 0x02) {
            ParseOpoWearPayload(pay + 2, avail - 2);
            EnterCriticalSection(&cs_);
            case_recheck_until_tick_ = GetTickCount64() + 2200;
            LeaveCriticalSection(&cs_);
            SendOpoFrame(0x0106, 0xF0, nullptr, 0);
            NotifyUiIfChanged();
        }
    }
}

bool OppoBtMonitor::DrainAndProcessOpo(int waitMs) {
    DWORD start = GetTickCount();
    std::vector<uint8_t> stream;

    while (WaitForSingleObject(stop_event_, 0) != WAIT_OBJECT_0) {
        EnterCriticalSection(&cs_);
        SOCKET s = (SOCKET)sock_;
        LeaveCriticalSection(&cs_);
        if (s == INVALID_SOCKET) return false;

        int elapsed = (int)(GetTickCount() - start);
        int rem = waitMs - elapsed;
        if (rem <= 0) break;

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        int sliceMs = (rem < 120) ? rem : 120;
        timeval tv = { sliceMs / 1000, (sliceMs % 1000) * 1000 };

        int r = select(0, &rfds, nullptr, nullptr, &tv);
        if (r < 0) {
            CloseEncoLink();
            return false;
        }
        if (r == 0) {
            if (WaitForSingleObject(wake_event_, 0) == WAIT_OBJECT_0) {
                // Re-signal wake_event_ so outer loop handles explicit refresh
                SetEvent(wake_event_);
                break;
            }
            continue;
        }

        uint8_t tmp[512];
        int n = recv(s, (char*)tmp, sizeof(tmp), 0);
        if (n <= 0) {
            CloseEncoLink();
            return false;
        }

        stream.insert(stream.end(), tmp, tmp + n);
        size_t pos = 0;
        while (pos < stream.size()) {
            if (stream[pos] != 0xAA) { pos++; continue; }
            if (pos + 2 > stream.size()) break;

            uint32_t totalLen = 0;
            size_t hdrIdx = pos + 1;
            int shift = 0;
            bool gotLen = false;
            while (hdrIdx < stream.size() && shift < 21) {
                uint8_t b = stream[hdrIdx++];
                totalLen |= (uint32_t)(b & 0x7F) << shift;
                shift += 7;
                if ((b & 0x80) == 0) { gotLen = true; break; }
            }
            if (!gotLen) break;
            if (totalLen < 2 || totalLen > 2048) { pos++; continue; }
            if (hdrIdx + totalLen > stream.size()) break;

            const uint8_t* body = &stream[hdrIdx];
            if (totalLen >= 7 && (body[0] & 0x07) == 0x00) {
                uint16_t cmd = (uint16_t)body[2] | ((uint16_t)body[3] << 8);
                uint8_t seq = body[4];
                uint16_t avail = (uint16_t)(totalLen - 7);
                const uint8_t* pay = body + 7;
                HandleOpoFrame(cmd, seq, pay, avail);
            }
            pos = hdrIdx + totalLen;
        }
        if (pos > 0) stream.erase(stream.begin(), stream.begin() + pos);
    }
    return true;
}

void OppoBtMonitor::ProbeFastPairStreamOnce(uint64_t mac) {
    if (stop_event_ && WaitForSingleObject(stop_event_, 0) == WAIT_OBJECT_0) return;

    // Fast Pair stream pushes 03 03 00 03 <L> <R> <Case> immediately on open,
    // providing the firmware-cached Case battery even while the lid is closed!
    SOCKET fp = ConnectRfcommWithTimeout(mac, GUID_GOOGLE_FAST_PAIR_SVC, 1100, stop_event_);
    if (fp == INVALID_SOCKET) return;

    DWORD start = GetTickCount();
    std::vector<uint8_t> buf;
    while ((int)(GetTickCount() - start) < 350 && buf.size() < 64) {
        if (stop_event_ && WaitForSingleObject(stop_event_, 0) == WAIT_OBJECT_0) break;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fp, &rfds);
        timeval tv = { 0, 80 * 1000 };
        if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;
        uint8_t tmp[128];
        int n = recv(fp, (char*)tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        buf.insert(buf.end(), tmp, tmp + n);
    }
    closesocket(fp);

    size_t pos = 0;
    while (pos + 4 <= buf.size()) {
        uint8_t grp = buf[pos];
        uint8_t code = buf[pos + 1];
        uint16_t len = ((uint16_t)buf[pos + 2] << 8) | (uint16_t)buf[pos + 3];
        if (pos + 4 + len > buf.size()) break;
        if (grp == 0x03 && code == 0x03 && len >= 3) {
            const uint8_t* d = &buf[pos + 4];
            int l = d[0] & 0x7F;
            int r = d[1] & 0x7F;
            int c = d[2] & 0x7F;
            bool lChg = (d[0] & 0x80) != 0;
            bool rChg = (d[1] & 0x80) != 0;
            bool cChg = (d[2] & 0x80) != 0;

            EnterCriticalSection(&cs_);
            // Fill any component not currently live in OPOv1 (e.g. closed case cached percentage!)
            if (l >= 1 && l <= 100 && !left_.live) {
                left_.pct = l;
                left_.charging = false; // cached while closed
            } else if (l >= 1 && l <= 100 && left_.live) {
                left_.pct = l;
                left_.charging = lChg;
            }
            if (r >= 1 && r <= 100 && !right_.live) {
                right_.pct = r;
                right_.charging = false;
            } else if (r >= 1 && r <= 100 && right_.live) {
                right_.pct = r;
                right_.charging = rChg;
            }
            if (c >= 1 && c <= 100 && !case_.live) {
                case_.pct = c;
                case_.charging = false; // dimmed/cached because lid is closed
            } else if (c >= 1 && c <= 100 && case_.live) {
                case_.pct = c;
                case_.charging = cChg;
            }
            GetLocalTime(&last_update_time_);
            LeaveCriticalSection(&cs_);
            NotifyUiIfChanged();
            break;
        }
        pos += 4 + len;
    }
}

bool OppoBtMonitor::ConnectEncoLink(uint64_t mac) {
    if (stop_event_ && WaitForSingleObject(stop_event_, 0) == WAIT_OBJECT_0) return false;
    CloseEncoLink();
    SOCKET s = ConnectRfcommWithTimeout(mac, GUID_OPPO_ENCO_LINK_SVC, 1600, stop_event_);
    if (s == INVALID_SOCKET) return false;

    EnterCriticalSection(&cs_);
    sock_ = (uintptr_t)s;
    fast_pair_queried_this_session_ = false;
    LeaveCriticalSection(&cs_);

    // Drain initial greeting / 0x0500
    DrainAndProcessOpo(180);

    // 1. Handshake 0x0100
    SendOpoFrame(0x0100, 0x01, nullptr, 0);
    DrainAndProcessOpo(180);

    // 2. Subscribe to real-time Battery (01), Wearing/Lid (02), and ANC (03) pushes
    uint8_t subPayload[4] = { 0x03, 0x01, 0x02, 0x03 };
    SendOpoFrame(0x0205, 0x02, subPayload, 4);
    DrainAndProcessOpo(120);

    // 3. Query Wearing/Lid 0x0109 first so lid state is known before Battery 0x0106
    SendOpoFrame(0x0109, 0xF2, nullptr, 0);
    DrainAndProcessOpo(180);
    SendOpoFrame(0x0106, 0xF0, nullptr, 0);
    DrainAndProcessOpo(180);

    // 4. If Case (or either bud) wasn't live because lid is closed, read Fast Pair cached battery once!
    EnterCriticalSection(&cs_);
    bool needFastPair = (!case_.live || case_.pct < 1);
    fast_pair_queried_this_session_ = true;
    LeaveCriticalSection(&cs_);

    if (needFastPair && (!stop_event_ || WaitForSingleObject(stop_event_, 0) != WAIT_OBJECT_0)) {
        ProbeFastPairStreamOnce(mac);
    }

    NotifyUiIfChanged(true);
    return true;
}

DWORD WINAPI OppoBtMonitor::WorkerThreadProc(LPVOID param) {
    std::unique_ptr<std::shared_ptr<OppoBtMonitor>> holder(
        static_cast<std::shared_ptr<OppoBtMonitor>*>(param));
    if (holder && *holder) {
        (*holder)->WorkerLoop();
    }
    return 0;
}

void OppoBtMonitor::WorkerLoop() {
    while (WaitForSingleObject(stop_event_, 0) != WAIT_OBJECT_0) {
        // Check SetupAPI connection & fallback battery (~10ms)
        SetupApiBtInfo sinfo = QuerySetupApi();

        EnterCriticalSection(&cs_);
        bt_found_ = sinfo.found;
        if (sinfo.found) {
            if (sinfo.mac_addr != 0) target_mac_ = sinfo.mac_addr;
            if (sinfo.name[0] != L'\0') wcscpy_s(device_name_, sinfo.name);
            fallback_pct_ = sinfo.battery;
            bt_is_oppo_ = sinfo.is_oppo;
        } else {
            fallback_pct_ = -1;
        }
        bt_connected_ = sinfo.connected;
        initial_scan_done_ = true;
        uint64_t mac = target_mac_;
        bool tryRfcomm = (mac != 0) && (sinfo.is_oppo || rfcomm_live_);
        SOCKET curSock = (SOCKET)sock_;
        LeaveCriticalSection(&cs_);

        if (!sinfo.connected) {
            // Headphones disconnected -> close socket, preserve last known L/R/Case in dimmed gray
            if (curSock != INVALID_SOCKET) CloseEncoLink();
            EnterCriticalSection(&cs_);
            left_.live = false;  left_.charging = false;
            right_.live = false; right_.charging = false;
            case_.live = false;  case_.charging = false;
            rfcomm_live_ = false;
            case_lid_open_ = false;
            case_recheck_until_tick_ = 0;
            LeaveCriticalSection(&cs_);
            NotifyUiIfChanged();

            // Sleep passively until WM_DEVICECHANGE / manual refresh / 150s timer wakes us
            HANDLE waits[2] = { stop_event_, wake_event_ };
            WaitForMultipleObjects(2, waits, FALSE, 150000);
            continue;
        }

        // Headphones ARE connected!
        if (!tryRfcomm) {
            // Generic Bluetooth headphones (non-OPPO): try FastPair once if MAC is known, otherwise use SetupAPI battery
            if (mac != 0 && !fast_pair_queried_this_session_) {
                fast_pair_queried_this_session_ = true;
                ProbeFastPairStreamOnce(mac);
            }
            EnterCriticalSection(&cs_);
            GetLocalTime(&last_update_time_);
            LeaveCriticalSection(&cs_);
            NotifyUiIfChanged();

            HANDLE waits[2] = { stop_event_, wake_event_ };
            WaitForMultipleObjects(2, waits, FALSE, 60000);
            continue;
        }

        if (curSock == INVALID_SOCKET) {
            if (!ConnectEncoLink(mac)) {
                // RFCOMM unavailable -> try Fast Pair stream once, else use Win32 SetupAPI fallback!
                ProbeFastPairStreamOnce(mac);

                EnterCriticalSection(&cs_);
                if (!rfcomm_live_ && sinfo.battery >= 1 && sinfo.battery <= 100) {
                    // SetupAPI fallback: if neither bud has a live RFCOMM reading, reflect SetupAPI %
                    if (left_.pct < 1) left_.pct = sinfo.battery;
                    if (right_.pct < 1) right_.pct = sinfo.battery;
                    GetLocalTime(&last_update_time_);
                }
                LeaveCriticalSection(&cs_);
                NotifyUiIfChanged();

                HANDLE waits[2] = { stop_event_, wake_event_ };
                WaitForMultipleObjects(2, waits, FALSE, 45000);
                continue;
            }
        } else {
            // Existing RFCOMM socket open -> send lightweight 9-byte poll for Wearing/Lid & Battery
            if (!SendOpoFrame(0x0109, 0xF2, nullptr, 0) ||
                !SendOpoFrame(0x0106, 0xF0, nullptr, 0)) {
                CloseEncoLink();
                continue;
            }
        }

        // Passively listen on the open RFCOMM socket for real-time lid/earbud pushes for up to 150s.
        // While the case lid is currently open (or within 2.2s of a wear/lid event), send a 9-byte 0x0106
        // verification so closing the lid ALWAYS extinguishes case_.live cleanly even if PLC lags ~500ms
        // or no wear event fires (e.g. closing empty case with both buds in ears); once closed, 0 traffic!
        DWORD listenStart = GetTickCount();
        while (WaitForSingleObject(stop_event_, 0) != WAIT_OBJECT_0) {
            if (WaitForSingleObject(wake_event_, 0) == WAIT_OBJECT_0) {
                break; // Explicit external poll requested
            }
            if ((GetTickCount() - listenStart) >= 150000) {
                break; // Periodic 2.5-min refresh
            }

            EnterCriticalSection(&cs_);
            bool caseCurrentlyLive = case_.live || case_lid_open_;
            ULONGLONG recheckUntil = case_recheck_until_tick_;
            LeaveCriticalSection(&cs_);

            ULONGLONG nowTick = GetTickCount64();
            bool inPostEventRecheck = (nowTick < recheckUntil);
            int waitSliceMs = inPostEventRecheck ? 700 : (caseCurrentlyLive ? 1800 : 1500);

            if (!DrainAndProcessOpo(waitSliceMs)) {
                // Socket dropped (e.g. buds put back in closed case) -> loop around immediately
                break;
            }

            if (inPostEventRecheck || caseCurrentlyLive) {
                EnterCriticalSection(&cs_);
                bool stillNeedCheck = (GetTickCount64() < case_recheck_until_tick_) || case_.live || case_lid_open_;
                LeaveCriticalSection(&cs_);
                if (stillNeedCheck) {
                    if (!SendOpoFrame(0x0106, 0xF0, nullptr, 0)) {
                        CloseEncoLink();
                        break;
                    }
                }
            }
        }
    }
}
