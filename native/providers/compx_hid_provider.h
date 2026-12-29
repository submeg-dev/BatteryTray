#pragma once
#include "battery_device.h"

class CompxHidProvider final : public IBatteryProvider {
public:
    explicit CompxHidProvider(int readTimeoutMs = 320) : read_timeout_ms_(readTimeoutMs) {}
    const wchar_t* Name() const override { return L"CompxHid"; }
    void Poll(std::vector<BatteryDevice>& outDevices) override;

private:
    int read_timeout_ms_ = 320;
};
