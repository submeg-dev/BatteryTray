#pragma once
#include "battery_device.h"
#include "../state.h"
#include "../oppo_bt.h"
#include <atomic>
#include <memory>

class AdvancedTwsProvider final : public IBatteryProvider {
public:
    AdvancedTwsProvider();
    ~AdvancedTwsProvider() override;

    const wchar_t* Name() const override { return L"AdvancedTws"; }

    // On-demand lifecycle: when enabled == false, does NOT initialize WinRT,
    // does NOT open BLE watchers, and does NOT create any worker threads.
    void Configure(bool enabled, HWND notifyHwnd, const PersistedConfig& initialCfg);
    bool IsEnabled() const { return enabled_.load(std::memory_order_acquire); }
    void RequestImmediatePoll();
    uint64_t GetDiscoveredOppoMac() const;

    void Poll(std::vector<BatteryDevice>& outDevices) override;
    void Shutdown() override;

private:
    struct BleWatcherImpl;

    mutable CRITICAL_SECTION cs_;
    std::atomic<bool> enabled_{ false };
    HWND notify_hwnd_ = nullptr;
    std::shared_ptr<OppoBtMonitor> oppo_monitor_;
    std::unique_ptr<BleWatcherImpl> ble_watcher_;
};
