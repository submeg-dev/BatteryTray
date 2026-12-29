#pragma once
#include "battery_device.h"

class LogitechHidppProvider final : public IBatteryProvider {
public:
    explicit LogitechHidppProvider(int readTimeoutMs = 90) : read_timeout_ms_(readTimeoutMs) {}
    const wchar_t* Name() const override { return L"LogitechHidpp"; }
    void Poll(std::vector<BatteryDevice>& outDevices) override;

private:
    int read_timeout_ms_ = 90;
};
