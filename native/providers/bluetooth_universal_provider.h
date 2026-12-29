#pragma once
#include "battery_device.h"

class BluetoothUniversalProvider final : public IBatteryProvider {
public:
    const wchar_t* Name() const override { return L"BluetoothUniversal"; }
    void Poll(std::vector<BatteryDevice>& outDevices) override;
};
