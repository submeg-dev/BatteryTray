#include "system_battery_provider.h"

void SystemBatteryProvider::Poll(std::vector<BatteryDevice>& outDevices) {
    SYSTEM_POWER_STATUS sps = {};
    if (!GetSystemPowerStatus(&sps)) {
        return;
    }
    // Bit 7 (128 = BATTERY_FLAG_NO_BATTERY): on desktops without a battery, add nothing.
    if ((sps.BatteryFlag & 128) != 0) {
        return;
    }
    if (sps.BatteryLifePercent > 100) {
        return;
    }

    BatteryDevice dev;
    dev.id = L"sys:battery";
    dev.name = L"Batería del portátil";
    dev.displayName = dev.name;
    dev.category = DeviceCategory::Laptop;
    dev.percent = static_cast<int>(sps.BatteryLifePercent);
    dev.isCharging = (sps.ACLineStatus == 1) || ((sps.BatteryFlag & 8) != 0);
    dev.voltageMv = 0;
    dev.connected = true;
    dev.live = true;
    dev.source = BatterySource::System;
    dev.lastSeenTick = GetTickCount64();
    dev.priority = 10;

    outDevices.push_back(std::move(dev));
}
