#pragma once
#include "battery_device.h"
#include "../state.h"
#include "bluetooth_universal_provider.h"
#include "compx_hid_provider.h"
#include "logitech_hidpp_provider.h"
#include "gamepad_provider.h"
#include "system_battery_provider.h"
#include "advanced_tws_provider.h"
#include <map>
#include <vector>

constexpr UINT WM_APP_DEVICES_UPDATED = WM_APP + 20;

class DeviceManager {
public:
    DeviceManager();
    ~DeviceManager();

    void Start(HWND notifyHwnd, const PersistedConfig& initialCfg);
    void Stop();

    void SetAdvancedTwsEnabled(bool enabled, const PersistedConfig& cfg);
    void SetDeviceAlias(const std::wstring& deviceId, const std::wstring& alias);
    void RequestPoll();
    void OnAsyncProviderUpdate();

    // Thread-safe copy of latest deduplicated & stabilized devices
    std::vector<BatteryDevice> GetDevices() const;

    // Projects current device list into BatterySnapshot (preserving UI compatibility)
    void FillSnapshot(BatterySnapshot& snap, const PersistedConfig& cfg) const;

    // True if a Bluetooth device is currently in its 10s disconnect grace period
    bool HasPendingGraceCleanup() const;

    uint64_t GetDiscoveredBtMac() const;

private:
    struct HysteresisState {
        int displayedPct = -1;
        bool lastCharging = false;
        ULONGLONG chargingStartTick = 0;
        int preChargePct = -1;

        bool postUnplugStabilizing = false;
        ULONGLONG unplugTick = 0;
        int candidatePct = -1;
        ULONGLONG candidateFirstTick = 0;
        int candidateCount = 0;
    };

    struct BtGraceEntry {
        BatteryDevice lastValidDevice;
        ULONGLONG lastConnectedTick = 0;
        bool inGrace = false;
    };

    struct TwsStabilityState {
        bool initialized = false;
        bool stableLive = false;
        bool stableLidOpen = false;

        bool pendingLive = false;
        int pendingLiveCount = 0;
        ULONGLONG pendingLiveFirstTick = 0;

        bool pendingLid = false;
        int pendingLidCount = 0;
        ULONGLONG pendingLidFirstTick = 0;
    };

    static DWORD WINAPI WorkerThreadProc(LPVOID param);
    void WorkerLoop();
    void RunPollCycle();

    void Deduplicate(std::vector<BatteryDevice>& devices) const;
    void ApplyNameResolutionAndAliases(std::vector<BatteryDevice>& devices);
    void ApplyChargingHysteresis(std::vector<BatteryDevice>& devices, ULONGLONG now);
    void ApplyBluetoothDisconnectDebounce(std::vector<BatteryDevice>& devices, ULONGLONG now);
    void ApplyTwsStabilityHysteresis(std::vector<BatteryDevice>& devices, ULONGLONG now);

    mutable CRITICAL_SECTION cs_;
    HWND notify_hwnd_ = nullptr;
    HANDLE stop_event_ = nullptr;
    HANDLE wake_event_ = nullptr;
    HANDLE thread_ = nullptr;

    BluetoothUniversalProvider bt_provider_;
    CompxHidProvider compx_provider_;
    LogitechHidppProvider logitech_provider_;
    GamepadProvider gamepad_provider_;
    SystemBatteryProvider system_provider_;
    AdvancedTwsProvider advanced_tws_provider_;

    std::vector<BatteryDevice> devices_;
    std::map<std::wstring, std::wstring> cached_names_;    // [DeviceNames]
    std::map<std::wstring, std::wstring> user_aliases_;    // [DeviceAliases]
    std::map<std::wstring, HysteresisState> hysteresis_;
    std::map<std::wstring, BtGraceEntry> bt_grace_;
    std::map<std::wstring, TwsStabilityState> tws_stability_;
    bool has_pending_grace_ = false;
    SYSTEMTIME last_poll_time_ = {};
};
