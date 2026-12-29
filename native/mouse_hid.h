#pragma once
#include "state.h"

enum class MousePollStatus {
    Disconnected = 0,
    Sleeping = 1,
    Active = 2
};

struct MousePollResult {
    MousePollStatus status = MousePollStatus::Disconnected;
    int percentage = -1;      // 1..100 (0% is strictly rejected)
    bool charging = false;
    bool wired = false;
    int voltage_mv = 0;       // e.g. 3950
    USHORT vid = 0;
    USHORT pid = 0;
    std::wstring device_name; // Resolved human-readable model name
};

// Queries ATK/VXE mice (VID 0x3554 / fallback 0x373B, UsagePage 0xFF02, Usage 0x0002)
// Closes HID handle immediately after the 17-byte transaction.
MousePollResult QueryAtkMouseBattery(int readTimeoutMs = 320);

// Pure Win32 memory read (~0.01ms) returning seconds since last user mouse/keyboard input
double GetUserIdleSeconds();
