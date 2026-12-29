#pragma once
#include "battery_device.h"

class SystemBatteryProvider final : public IBatteryProvider {
public:
    const wchar_t* Name() const override { return L"SystemBattery"; }
    void Poll(std::vector<BatteryDevice>& outDevices) override;
};
