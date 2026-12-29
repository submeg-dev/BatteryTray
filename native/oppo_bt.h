#pragma once
#include "state.h"
#include <memory>

// Custom message posted to main HWND whenever OPPO earbuds push a real-time battery/wear update
constexpr UINT WM_APP_BT_UPDATED = WM_APP + 10;

struct SetupApiBtInfo {
    bool found = false;
    bool connected = false;
    bool is_oppo = false;
    int battery = -1;             // 0..100 from DEVPKEY_Bluetooth_Battery
    uint64_t mac_addr = 0;        // Dynamically discovered MAC
    wchar_t name[64] = L"";
};

class OppoBtMonitor : public std::enable_shared_from_this<OppoBtMonitor> {
public:
    OppoBtMonitor();
    ~OppoBtMonitor();

    void Start(HWND notifyHwnd, const PersistedConfig& initialCfg);
    void Stop();

    // Triggers an immediate poll (SetupAPI + RFCOMM 0x0106/0x0109 or reconnect)
    void RequestImmediatePoll();

    // Copies current Bluetooth state into snapshot safely
    void ReadState(BatterySnapshot& snap);

    uint64_t GetDiscoveredMac() const;
    bool IsInitialScanDone() const;
    bool IsOppoSessionActive() const;

private:
    static DWORD WINAPI WorkerThreadProc(LPVOID param);
    void WorkerLoop();

    SetupApiBtInfo QuerySetupApi();
    bool ConnectEncoLink(uint64_t mac);
    void CloseEncoLink();
    bool SendOpoFrame(uint16_t cmd, uint8_t seq, const uint8_t* payload, uint16_t plen);
    bool DrainAndProcessOpo(int waitMs);
    void HandleOpoFrame(uint16_t cmd, uint8_t seq, const uint8_t* pay, uint16_t avail);
    void ParseOpoBatteryPayload(const uint8_t* p, int len);
    void ParseOpoWearPayload(const uint8_t* p, int len);
    void ProbeFastPairStreamOnce(uint64_t mac);
    void NotifyUiIfChanged(bool force = false);

    mutable CRITICAL_SECTION cs_;
    HWND notify_hwnd_ = nullptr;
    HANDLE stop_event_ = nullptr;
    HANDLE wake_event_ = nullptr;
    HANDLE thread_ = nullptr;
    uintptr_t sock_ = ~(uintptr_t)0; // INVALID_SOCKET without pulling winsock2.h into header

    uint64_t target_mac_ = 0;
    wchar_t device_name_[64] = L"";
    bool bt_found_ = false;
    bool bt_is_oppo_ = false;
    bool bt_connected_ = false;
    bool rfcomm_live_ = false;
    bool case_lid_open_ = false;
    bool initial_scan_done_ = false;
    int fallback_pct_ = -1;
    bool fast_pair_queried_this_session_ = false;
    ULONGLONG case_recheck_until_tick_ = 0;

    struct LastNotifiedState {
        bool valid = false;
        bool connected = false;
        bool rfcomm_live = false;
        bool lid_open = false;
        RingItemState left;
        RingItemState right;
        RingItemState case_box;
    } last_notified_;

    RingItemState left_;
    RingItemState right_;
    RingItemState case_;
    SYSTEMTIME last_update_time_ = {};
};
