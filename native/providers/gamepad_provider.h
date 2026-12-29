#pragma once
#include "battery_device.h"

class GamepadProvider final : public IBatteryProvider {
public:
    ~GamepadProvider() override { Shutdown(); }
    const wchar_t* Name() const override { return L"Gamepad"; }
    void Poll(std::vector<BatteryDevice>& outDevices) override;
    void Shutdown() override;

private:
    void PollXInput(std::vector<BatteryDevice>& outDevices);
    void PollSonyDualSenseDualShock(std::vector<BatteryDevice>& outDevices);

    HMODULE xinput_dll_ = nullptr;
    void* fn_get_battery_ = nullptr;
    bool xinput_tried_ = false;
};
