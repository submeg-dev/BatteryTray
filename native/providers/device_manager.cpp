#include "device_manager.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {

constexpr ULONGLONG kChargeStabilizeMs      = 60000; // 60s charging hysteresis lock
constexpr ULONGLONG kUnplugStabilizeWindow  = 45000; // 45s window after unplugging
constexpr ULONGLONG kUnplugConfirmMinSpanMs = 8000;  // ~10-15s across 2 consecutive coherent readings
constexpr ULONGLONG kBtDisconnectGraceMs    = 10000; // 10s Bluetooth disconnect debounce

std::wstring TwsParentKey(const BatteryDevice& d) {
    if (d.btAddress != 0) {
        wchar_t buf[32];
        swprintf_s(buf, L"mac:%012llx", static_cast<unsigned long long>(d.btAddress));
        return buf;
    }
    if (d.id.size() > 2 && d.id[d.id.size() - 2] == L':') {
        return d.id.substr(0, d.id.size() - 2);
    }
    return d.id;
}

std::wstring BuildFamilyKey(const BatteryDevice& d) {
    if (d.vid == 0) return L"";
    wchar_t buf[64];
    swprintf_s(buf, L"vid:%04x:%ls", static_cast<unsigned>(d.vid),
        BtToLowerW(DeviceCategoryToString(d.category)).c_str());
    return buf;
}

bool NamesLikelySameDevice(const std::wstring& a, const std::wstring& b) {
    std::wstring la = BtToLowerW(BtTrimW(a));
    std::wstring lb = BtToLowerW(BtTrimW(b));
    if (la.empty() || lb.empty()) return false;
    if (la == lb) return true;
    if (la.size() >= 4 && lb.find(la) != std::wstring::npos) return true;
    if (lb.size() >= 4 && la.find(lb) != std::wstring::npos) return true;
    return false;
}

bool IsBluetoothSource(BatterySource s) {
    return s == BatterySource::Bluetooth || s == BatterySource::BLE;
}

bool IsAdvancedTwsDevice(const BatteryDevice& d) {
    return d.isTwsChild || d.category == DeviceCategory::ChargingCase;
}

bool IsTwsChildId(const std::wstring& id) {
    if (id.size() < 2) return false;
    wchar_t last = id.back();
    return id[id.size() - 2] == L':' && (last == L'L' || last == L'R' || last == L'C');
}

bool IsSupersededByDevice(const BatteryDevice& cand, const BatteryDevice& existing) {
    // Exact ID match
    if (cand.id == existing.id) {
        return true;
    }

    // Same Bluetooth MAC: if a richer provider (e.g. AdvancedTws L/R/Case) already owns this MAC,
    // suppress the lower-priority single generic BluetoothUniversal entry
    if (cand.btAddress != 0 && existing.btAddress != 0 && cand.btAddress == existing.btAddress) {
        if (!cand.isTwsChild) {
            return true;
        }
        if (cand.isTwsChild && existing.isTwsChild && cand.twsRole == existing.twsRole) {
            return true;
        }
    }

    // Cross-provider duplicate (e.g. Compx/Logitech mouse also showing up in BluetoothUniversal,
    // or AdvancedTws L/R/Case matching a BluetoothUniversal audio device by name)
    if (existing.priority > cand.priority) {
        // Active OppoTws RFCOMM children (priority 55) supersede any RPA FastPairBle shadow children (priority 50)
        if (existing.isTwsChild && existing.source == BatterySource::Bluetooth && existing.priority >= 55 &&
            cand.isTwsChild && cand.source == BatterySource::BLE &&
            _wcsicmp(cand.name.c_str(), L"Fast Pair Earbuds") == 0) {
            return true;
        }

        if (existing.isTwsChild && !cand.isTwsChild && IsBluetoothSource(cand.source) &&
            NamesLikelySameDevice(existing.name, cand.name)) {
            return true;
        }

        bool sameGroup = (existing.category == cand.category) ||
            ((existing.category == DeviceCategory::Earbuds || existing.category == DeviceCategory::Headphones ||
              existing.category == DeviceCategory::ChargingCase) &&
             (cand.category == DeviceCategory::Earbuds || cand.category == DeviceCategory::Headphones));

        if (sameGroup && !cand.isTwsChild && NamesLikelySameDevice(existing.name, cand.name)) {
            return true;
        }

        // Special case: Compx mouse connected via BLE-HID or 2.4GHz while BT also reports a generic mouse
        if (existing.category == DeviceCategory::Mouse && cand.category == DeviceCategory::Mouse &&
            existing.priority >= 30 && cand.priority <= 10 &&
            (cand.source == BatterySource::BLE || cand.source == BatterySource::Bluetooth) &&
            NamesLikelySameDevice(existing.name, cand.name)) {
            return true;
        }
    }

    return false;
}

} // namespace

DeviceManager::DeviceManager() {
    InitializeCriticalSection(&cs_);
}

DeviceManager::~DeviceManager() {
    Stop();
    DeleteCriticalSection(&cs_);
}

void DeviceManager::Start(HWND notifyHwnd, const PersistedConfig& initialCfg) {
    EnterCriticalSection(&cs_);
    notify_hwnd_ = notifyHwnd;
    cached_names_ = LoadIniSectionMap(L"DeviceNames");
    user_aliases_ = LoadIniSectionMap(L"DeviceAliases");
    LeaveCriticalSection(&cs_);

    // Configure AdvancedTwsProvider strictly on-demand (does nothing when false)
    advanced_tws_provider_.Configure(initialCfg.advanced_tws_ble, notifyHwnd, initialCfg);

    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    wake_event_ = CreateEventW(nullptr, FALSE, TRUE, nullptr); // signaled for instant initial poll
    thread_ = CreateThread(nullptr, 65536, &DeviceManager::WorkerThreadProc, this,
        STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
}

void DeviceManager::Stop() {
    if (stop_event_) SetEvent(stop_event_);
    if (wake_event_) SetEvent(wake_event_);
    if (thread_) {
        WaitForSingleObject(thread_, INFINITE);
        CloseHandle(thread_);
        thread_ = nullptr;
    }
    if (stop_event_) { CloseHandle(stop_event_); stop_event_ = nullptr; }
    if (wake_event_) { CloseHandle(wake_event_); wake_event_ = nullptr; }

    advanced_tws_provider_.Shutdown();
    gamepad_provider_.Shutdown();
    bt_provider_.Shutdown();
    compx_provider_.Shutdown();
    logitech_provider_.Shutdown();
    system_provider_.Shutdown();
}

void DeviceManager::SetAdvancedTwsEnabled(bool enabled, const PersistedConfig& cfg) {
    advanced_tws_provider_.Configure(enabled, notify_hwnd_, cfg);

    if (!enabled) {
        HWND notify = nullptr;
        EnterCriticalSection(&cs_);
        notify = notify_hwnd_;

        // Immediately purge all AdvancedTwsProvider devices (L/R/Case) without waiting for 10s debounce
        devices_.erase(
            std::remove_if(devices_.begin(), devices_.end(), [](const BatteryDevice& d) {
                return IsAdvancedTwsDevice(d);
            }),
            devices_.end());

        for (auto it = bt_grace_.begin(); it != bt_grace_.end(); ) {
            if (IsAdvancedTwsDevice(it->second.lastValidDevice) || IsTwsChildId(it->first)) {
                hysteresis_.erase(it->first);
                it = bt_grace_.erase(it);
            } else {
                ++it;
            }
        }

        for (auto it = hysteresis_.begin(); it != hysteresis_.end(); ) {
            if (IsTwsChildId(it->first)) {
                it = hysteresis_.erase(it);
            } else {
                ++it;
            }
        }

        tws_stability_.clear();

        bool anyGrace = false;
        for (const auto& kv : bt_grace_) {
            if (kv.second.inGrace) {
                anyGrace = true;
                break;
            }
        }
        has_pending_grace_ = anyGrace;
        LeaveCriticalSection(&cs_);

        if (notify) {
            PostMessageW(notify, WM_APP_DEVICES_UPDATED, 0, 0);
        }
    }

    RequestPoll();
}

void DeviceManager::SetDeviceAlias(const std::wstring& deviceId, const std::wstring& alias) {
    if (deviceId.empty()) return;
    std::wstring trimmed = BtTrimW(alias);
    SaveIniSectionValue(L"DeviceAliases", deviceId, trimmed);

    EnterCriticalSection(&cs_);
    if (trimmed.empty()) {
        user_aliases_.erase(deviceId);
    } else {
        user_aliases_[deviceId] = trimmed;
    }
    for (auto& d : devices_) {
        if (d.id == deviceId) {
            d.displayName = trimmed.empty() ? d.name : trimmed;
        }
    }
    LeaveCriticalSection(&cs_);
}

void DeviceManager::RequestPoll() {
    if (advanced_tws_provider_.IsEnabled()) {
        advanced_tws_provider_.RequestImmediatePoll();
    }
    if (wake_event_) SetEvent(wake_event_);
}

void DeviceManager::OnAsyncProviderUpdate() {
    // Harvest already-updated state from OppoBtMonitor / BleWatcher without re-waking OppoBtMonitor
    // (prevents self-triggering WM_APP_BT_UPDATED -> RequestImmediatePoll infinite RFCOMM poll storm)
    if (wake_event_) SetEvent(wake_event_);
}

std::vector<BatteryDevice> DeviceManager::GetDevices() const {
    EnterCriticalSection(&cs_);
    auto copy = devices_;
    LeaveCriticalSection(&cs_);
    return copy;
}

bool DeviceManager::HasPendingGraceCleanup() const {
    EnterCriticalSection(&cs_);
    bool pending = has_pending_grace_;
    LeaveCriticalSection(&cs_);
    return pending;
}

uint64_t DeviceManager::GetDiscoveredBtMac() const {
    uint64_t mac = advanced_tws_provider_.GetDiscoveredOppoMac();
    if (mac != 0) return mac;

    EnterCriticalSection(&cs_);
    for (const auto& d : devices_) {
        if (d.btAddress != 0 &&
            (d.category == DeviceCategory::Headphones || d.category == DeviceCategory::Earbuds)) {
            mac = d.btAddress;
            break;
        }
    }
    LeaveCriticalSection(&cs_);
    return mac;
}

DWORD WINAPI DeviceManager::WorkerThreadProc(LPVOID param) {
    static_cast<DeviceManager*>(param)->WorkerLoop();
    return 0;
}

void DeviceManager::WorkerLoop() {
    HANDLE waits[2] = { stop_event_, wake_event_ };
    while (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
        if (WaitForSingleObject(stop_event_, 0) == WAIT_OBJECT_0) break;
        RunPollCycle();
    }
}

void DeviceManager::RunPollCycle() {
    std::vector<BatteryDevice> raw;
    raw.reserve(12);

    // Poll all lightweight providers (each closes its handles immediately)
    compx_provider_.Poll(raw);
    logitech_provider_.Poll(raw);
    bt_provider_.Poll(raw);
    gamepad_provider_.Poll(raw);
    system_provider_.Poll(raw);

    if (advanced_tws_provider_.IsEnabled()) {
        advanced_tws_provider_.Poll(raw);
    }

    ULONGLONG now = GetTickCount64();

    // 1. Deduplicate (prefer richer providers over generic Bluetooth)
    Deduplicate(raw);

    // 2. Apply [DeviceNames] generic-name fix and [DeviceAliases]
    ApplyNameResolutionAndAliases(raw);

    // 3. Apply charging hysteresis (+/-5% plug/unplug stabilization)
    ApplyChargingHysteresis(raw, now);

    // 4. Apply 10s Bluetooth disconnect debounce (preserving TWS siblings while primary bud is connected)
    ApplyBluetoothDisconnectDebounce(raw, now);

    // 5. Apply ~2.5s / 2-reading stability hysteresis to TWS lidOpen & live/inCase transitions
    ApplyTwsStabilityHysteresis(raw, now);

    // 6. Final deduplication pass so no grace-preserved generic BT node can duplicate active TWS children
    Deduplicate(raw);

    // Sort cleanly by category then display name for deterministic order
    std::stable_sort(raw.begin(), raw.end(), [](const BatteryDevice& a, const BatteryDevice& b) {
        if (a.category != b.category) {
            return static_cast<int>(a.category) < static_cast<int>(b.category);
        }
        if (a.isTwsChild && b.isTwsChild && a.btAddress == b.btAddress) {
            auto roleRank = [](wchar_t r) { return r == L'L' ? 0 : (r == L'R' ? 1 : 2); };
            return roleRank(a.twsRole) < roleRank(b.twsRole);
        }
        return _wcsicmp(a.EffectiveName().c_str(), b.EffectiveName().c_str()) < 0;
    });

    SYSTEMTIME st = {};
    GetLocalTime(&st);

    EnterCriticalSection(&cs_);
    devices_ = std::move(raw);
    last_poll_time_ = st;
    LeaveCriticalSection(&cs_);

    if (notify_hwnd_) {
        PostMessageW(notify_hwnd_, WM_APP_DEVICES_UPDATED, 0, 0);
    }
}

void DeviceManager::Deduplicate(std::vector<BatteryDevice>& devices) const {
    if (devices.size() <= 1) return;

    // Sort descending by priority so richer providers (AdvancedTws=55/50, Compx=40, Logitech=30) come first
    std::stable_sort(devices.begin(), devices.end(), [](const BatteryDevice& a, const BatteryDevice& b) {
        return a.priority > b.priority;
    });

    std::vector<BatteryDevice> kept;
    kept.reserve(devices.size());

    for (auto& cand : devices) {
        bool suppressed = false;

        for (const auto& k : kept) {
            if (IsSupersededByDevice(cand, k)) {
                suppressed = true;
                break;
            }
        }

        if (!suppressed) {
            kept.push_back(std::move(cand));
        }
    }

    devices = std::move(kept);
}

void DeviceManager::ApplyNameResolutionAndAliases(std::vector<BatteryDevice>& devices) {
    EnterCriticalSection(&cs_);
    for (auto& d : devices) {
        std::wstring familyKey = BuildFamilyKey(d);
        bool generic = IsGenericDeviceName(d.name);

        if (!generic) {
            // Persist real name for future sessions / dongle fallback
            auto itId = cached_names_.find(d.id);
            if (itId == cached_names_.end() || itId->second != d.name) {
                cached_names_[d.id] = d.name;
                SaveIniSectionValue(L"DeviceNames", d.id, d.name);
            }
            if (!familyKey.empty()) {
                auto itFam = cached_names_.find(familyKey);
                if (itFam == cached_names_.end() || itFam->second != d.name) {
                    cached_names_[familyKey] = d.name;
                    SaveIniSectionValue(L"DeviceNames", familyKey, d.name);
                }
            }
        } else {
            // Device reported a generic name -> resolve from [DeviceNames] by exact id, then VID family
            auto itId = cached_names_.find(d.id);
            if (itId != cached_names_.end() && !IsGenericDeviceName(itId->second)) {
                d.name = itId->second;
            } else if (!familyKey.empty()) {
                auto itFam = cached_names_.find(familyKey);
                if (itFam != cached_names_.end() && !IsGenericDeviceName(itFam->second)) {
                    d.name = itFam->second;
                }
            }
        }

        // Apply custom user alias from [DeviceAliases] if present
        auto itAlias = user_aliases_.find(d.id);
        if (itAlias != user_aliases_.end() && !itAlias->second.empty()) {
            d.displayName = itAlias->second;
        } else {
            d.displayName = d.name;
        }
    }
    LeaveCriticalSection(&cs_);
}

void DeviceManager::ApplyChargingHysteresis(std::vector<BatteryDevice>& devices, ULONGLONG now) {
    EnterCriticalSection(&cs_);
    for (auto& d : devices) {
        if (!d.live || d.percent < 0 || d.percent > 100) {
            // Preserve last displayed percentage if sleeping/cached
            auto it = hysteresis_.find(d.id);
            if (it != hysteresis_.end() && d.percent < 0 && it->second.displayedPct >= 0) {
                d.percent = it->second.displayedPct;
            }
            continue;
        }

        auto& st = hysteresis_[d.id];
        if (st.displayedPct < 0) {
            st.displayedPct = d.percent;
            st.lastCharging = d.isCharging;
            if (d.isCharging) {
                st.chargingStartTick = now;
                st.preChargePct = d.percent;
            }
            continue;
        }

        int rawPct = d.percent;

        // Transition: Discharging -> Charging
        if (!st.lastCharging && d.isCharging) {
            st.chargingStartTick = now;
            st.preChargePct = st.displayedPct;
            st.postUnplugStabilizing = false;
            st.candidateCount = 0;
        }
        // Transition: Charging -> Discharging
        else if (st.lastCharging && !d.isCharging) {
            st.postUnplugStabilizing = true;
            st.unplugTick = now;
            st.candidatePct = -1;
            st.candidateCount = 0;
        }

        st.lastCharging = d.isCharging;

        if (d.isCharging) {
            // First 60s of voltage stabilization: never allow displayed % to drop below pre-charge %
            if ((now - st.chargingStartTick) < kChargeStabilizeMs && st.preChargePct >= 0) {
                if (rawPct < st.preChargePct) {
                    rawPct = st.preChargePct;
                }
            }
            st.displayedPct = rawPct;
            d.percent = st.displayedPct;
        } else {
            if (st.postUnplugStabilizing) {
                if ((now - st.unplugTick) > kUnplugStabilizeWindow) {
                    st.postUnplugStabilizing = false;
                    st.candidateCount = 0;
                    st.displayedPct = rawPct;
                    d.percent = st.displayedPct;
                } else {
                    int delta = rawPct - st.displayedPct;
                    // Ignore instantaneous upward jumps or abrupt variations >= 3% until 2 consecutive coherent readings (~10-15s)
                    if (delta > 0 || std::abs(delta) >= 3) {
                        if (st.candidateCount > 0 && std::abs(rawPct - st.candidatePct) <= 2) {
                            st.candidateCount++;
                            if (st.candidateCount >= 2 && (now - st.candidateFirstTick) >= kUnplugConfirmMinSpanMs) {
                                st.displayedPct = rawPct;
                                st.postUnplugStabilizing = false;
                                st.candidateCount = 0;
                            }
                        } else {
                            st.candidatePct = rawPct;
                            st.candidateFirstTick = now;
                            st.candidateCount = 1;
                        }
                        d.percent = st.displayedPct;
                    } else {
                        // Small smooth downward step (0..-2%) is immediately valid
                        st.displayedPct = rawPct;
                        st.candidateCount = 0;
                        d.percent = st.displayedPct;
                    }
                }
            } else {
                st.displayedPct = rawPct;
                d.percent = st.displayedPct;
            }
        }
    }
    LeaveCriticalSection(&cs_);
}

void DeviceManager::ApplyBluetoothDisconnectDebounce(std::vector<BatteryDevice>& devices, ULONGLONG now) {
    bool advTwsEnabled = advanced_tws_provider_.IsEnabled();
    std::map<std::wstring, bool> presentBtIds;

    EnterCriticalSection(&cs_);

    if (!advTwsEnabled) {
        // Ensure no AdvancedTws entries linger in grace cache when feature is disabled
        for (auto it = bt_grace_.begin(); it != bt_grace_.end(); ) {
            if (IsAdvancedTwsDevice(it->second.lastValidDevice) || IsTwsChildId(it->first)) {
                it = bt_grace_.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::map<std::wstring, bool> activeTwsParents;
    for (const auto& d : devices) {
        if (IsBluetoothSource(d.source) && d.connected && d.percent >= 0) {
            if (!advTwsEnabled && IsAdvancedTwsDevice(d)) continue;
            presentBtIds[d.id] = true;
            if (d.isTwsChild) {
                activeTwsParents[TwsParentKey(d)] = true;
            }
            auto& g = bt_grace_[d.id];
            g.lastValidDevice = d;
            g.lastConnectedTick = now;
            g.inGrace = false;
        }
    }

    bool anyGrace = false;
    for (auto it = bt_grace_.begin(); it != bt_grace_.end(); ) {
        if (presentBtIds.find(it->first) != presentBtIds.end()) {
            ++it;
            continue;
        }

        // If a higher-priority device (e.g. AdvancedTws L/R/Case) now supersedes this grace entry,
        // drop the superseded generic BT entry immediately instead of resurrecting it for 10s
        bool superseded = false;
        for (const auto& cur : devices) {
            if (IsSupersededByDevice(it->second.lastValidDevice, cur)) {
                superseded = true;
                break;
            }
        }
        if (superseded) {
            it = bt_grace_.erase(it);
            continue;
        }

        // While any primary sibling TWS earbud stays connected to PC, NEVER drop the secondary bud
        // or ChargingCase card due to transient packets / 0xFF — keep its last valid cached reading!
        bool keepTwsSiblingCached = advTwsEnabled &&
            it->second.lastValidDevice.isTwsChild &&
            activeTwsParents.find(TwsParentKey(it->second.lastValidDevice)) != activeTwsParents.end();

        if (keepTwsSiblingCached) {
            BatteryDevice preserved = it->second.lastValidDevice;
            preserved.connected = true;
            preserved.live = false;
            preserved.isCharging = false;
            preserved.lidOpen = false;
            it->second.lastConnectedTick = now;
            it->second.inGrace = false;
            devices.push_back(std::move(preserved));
            ++it;
            continue;
        }

        ULONGLONG elapsed = now - it->second.lastConnectedTick;
        if (elapsed < kBtDisconnectGraceMs) {
            // Keep visible with last valid percentage during 10-second grace window
            BatteryDevice preserved = it->second.lastValidDevice;
            preserved.connected = true;
            if (preserved.category == DeviceCategory::ChargingCase) {
                preserved.live = false;
                preserved.lidOpen = false;
                preserved.isCharging = false;
            } else {
                preserved.live = true;
            }
            it->second.inGrace = true;
            devices.push_back(std::move(preserved));
            anyGrace = true;
            ++it;
        } else {
            // Grace period expired -> retire disconnected Bluetooth device
            tws_stability_.erase(it->first);
            it = bt_grace_.erase(it);
        }
    }

    has_pending_grace_ = anyGrace;
    LeaveCriticalSection(&cs_);
}

void DeviceManager::ApplyTwsStabilityHysteresis(std::vector<BatteryDevice>& devices, ULONGLONG /*now*/) {
    EnterCriticalSection(&cs_);

    for (auto& d : devices) {
        if (!d.isTwsChild) continue;

        bool isCase = (d.category == DeviceCategory::ChargingCase);

        // OppoTws (RFCOMM 0x0106/0x0204) and BLE advertisements (with RSSI + TTL filtering in AdvancedTwsProvider)
        // already provide clean, authoritative L/R/Case state. Never delay or block Open <-> Closed or Active <-> InCase
        // transitions, and never synthesize bounce timers or ghost open states on top.
        if (isCase) {
            d.live = (d.lidOpen || d.isCharging);
            if (!d.live) {
                d.lidOpen = false;
                d.isCharging = false;
            }
        } else {
            d.lidOpen = false;
            if (!d.live) {
                d.isCharging = false;
            }
        }

        auto& st = tws_stability_[d.id];
        st.initialized = true;
        st.stableLidOpen = d.lidOpen;
        st.stableLive = d.live;
        st.pendingLidCount = 0;
        st.pendingLiveCount = 0;
    }

    LeaveCriticalSection(&cs_);
}

void DeviceManager::FillSnapshot(BatterySnapshot& snap, const PersistedConfig& cfg) const {
    EnterCriticalSection(&cs_);
    snap.devices = devices_;
    SYSTEMTIME pollTime = last_poll_time_;
    LeaveCriticalSection(&cs_);

    // Reset dynamic presence flags before projecting from universal devices
    snap.mouse_present = false;
    snap.mouse.live = false;
    snap.mouse.charging = false;
    snap.mouse.wired = false;
    snap.mouse.sleeping = false;

    snap.bt_found = false;
    snap.bt_connected = false;
    snap.bt_rfcomm_live = false;
    snap.bt_is_tws_split = false;
    snap.case_lid_open = false;
    snap.bt_fallback_pct = -1;
    snap.left_bud.live = false;  snap.left_bud.charging = false;
    snap.right_bud.live = false; snap.right_bud.charging = false;
    snap.case_box.live = false;  snap.case_box.charging = false;

    bool foundMouse = false;
    bool foundCase = false;
    bool foundAudio = false;
    bool foundTwsSplit = false;

    for (const auto& d : snap.devices) {
        if (!foundMouse && d.category == DeviceCategory::Mouse) {
            foundMouse = true;
            snap.mouse_present = d.connected;
            if (d.percent >= 1 && d.percent <= 100) {
                snap.mouse.pct = d.percent;
            }
            snap.mouse.charging = d.isCharging;
            snap.mouse.wired = d.wired;
            snap.mouse.sleeping = d.sleeping;
            snap.mouse.live = d.live;
            if (d.voltageMv >= 2500) snap.mouse.voltage_mv = d.voltageMv;
            wcsncpy_s(snap.mouse_name, d.EffectiveName().c_str(), _TRUNCATE);
            if (d.live) snap.last_mouse_time = pollTime;
        } else if (d.isTwsChild && d.twsRole == L'L') {
            foundAudio = true;
            foundTwsSplit = true;
            snap.bt_found = true;
            snap.bt_connected = snap.bt_connected || d.connected;
            snap.bt_rfcomm_live = snap.bt_rfcomm_live || d.live;
            snap.bt_is_tws_split = true;
            snap.left_bud.pct = d.percent;
            snap.left_bud.charging = d.isCharging;
            snap.left_bud.live = d.live;
            snap.left_bud.in_ear = d.inEar;
            snap.left_bud.out_of_case = d.outOfCase;
            wcsncpy_s(snap.bt_name, d.EffectiveName().c_str(), _TRUNCATE);
            snap.last_bt_time = pollTime;
        } else if (d.isTwsChild && d.twsRole == L'R') {
            foundAudio = true;
            foundTwsSplit = true;
            snap.bt_found = true;
            snap.bt_connected = snap.bt_connected || d.connected;
            snap.bt_rfcomm_live = snap.bt_rfcomm_live || d.live;
            snap.bt_is_tws_split = true;
            snap.right_bud.pct = d.percent;
            snap.right_bud.charging = d.isCharging;
            snap.right_bud.live = d.live;
            snap.right_bud.in_ear = d.inEar;
            snap.right_bud.out_of_case = d.outOfCase;
            wcsncpy_s(snap.bt_name, d.EffectiveName().c_str(), _TRUNCATE);
            snap.last_bt_time = pollTime;
        } else if (d.category == DeviceCategory::ChargingCase) {
            foundCase = true;
            snap.bt_is_tws_split = true;
            snap.case_box.pct = d.percent;
            snap.case_box.charging = d.isCharging;
            snap.case_box.live = d.live;
            snap.case_lid_open = d.lidOpen;
        } else if (!foundAudio &&
                   (d.category == DeviceCategory::Headphones || d.category == DeviceCategory::Earbuds)) {
            foundAudio = true;
            snap.bt_found = true;
            snap.bt_connected = d.connected;
            snap.bt_fallback_pct = d.percent;
            wcsncpy_s(snap.bt_name, d.EffectiveName().c_str(), _TRUNCATE);
            snap.last_bt_time = pollTime;
        }
    }

    // Never inject ghost ChargingCase rows when no TWS earbuds with case are detected
    if (!foundCase) {
        snap.case_box.pct = -1;
        snap.case_box.live = false;
        snap.case_box.charging = false;
        snap.case_lid_open = false;
    }

    // If no TWS split earbuds are active, don't let stale cached L/R percentages trigger split view
    if (!foundTwsSplit) {
        snap.left_bud.pct = -1;
        snap.right_bud.pct = -1;
        snap.bt_is_tws_split = false;
    }

    // Preserve last cached mouse name/pct if mouse is currently absent
    if (!foundMouse) {
        if (snap.mouse.pct < 1 && cfg.last_mouse_pct >= 1) {
            snap.mouse.pct = cfg.last_mouse_pct;
        }
        if (snap.mouse_name[0] == L'\0' && cfg.last_mouse_name[0] != L'\0') {
            wcscpy_s(snap.mouse_name, cfg.last_mouse_name);
        }
    }
}
