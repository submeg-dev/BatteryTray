#include "advanced_tws_provider.h"
#include <windows.devices.bluetooth.advertisement.h>
#include <windows.storage.streams.h>
#include <robuffer.h>
#include <roapi.h>
#include <winstring.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>

namespace {

using namespace ABI::Windows::Devices::Bluetooth::Advertisement;
using namespace ABI::Windows::Foundation;
using namespace ABI::Windows::Foundation::Collections;
using namespace ABI::Windows::Storage::Streams;

using RoInitializeFn = HRESULT(WINAPI*)(RO_INIT_TYPE);
using RoUninitializeFn = void(WINAPI*)();
using RoGetActivationFactoryFn = HRESULT(WINAPI*)(HSTRING, REFIID, void**);
using WindowsCreateStringReferenceFn = HRESULT(WINAPI*)(PCWSTR, UINT32, HSTRING_HEADER*, HSTRING*);

constexpr int16_t kMinTwsBleRssiDbm   = -65;
constexpr ULONGLONG kBleTwsStaleMs    = 45000;
constexpr ULONGLONG kBleOpenBeaconTtl = 4500; // Open-lid BLE beacons broadcast every ~200ms; expire open state cleanly when lid closes

struct BleTwsRecord {
    uint64_t btAddr = 0;
    std::wstring name;
    bool isAirPods = false;
    int leftPct = -1;
    bool leftChg = false;
    bool leftLive = false;
    int rightPct = -1;
    bool rightChg = false;
    bool rightLive = false;
    int casePct = -1;
    bool caseChg = false;
    bool hasCase = false;
    bool lidOpen = false;
    ULONGLONG lastSeenTick = 0;
    ULONGLONG lastLidOpenTick = 0;
};

const wchar_t* AirPodsModelName(uint16_t modelId) {
    switch (modelId) {
    case 0x0220: return L"AirPods";
    case 0x0F20: return L"AirPods (2nd gen)";
    case 0x1320: return L"AirPods (3rd gen)";
    case 0x1920: return L"AirPods (4th gen)";
    case 0x1B20: return L"AirPods 4 (ANC)";
    case 0x0E20: return L"AirPods Pro";
    case 0x1420: return L"AirPods Pro (2nd gen)";
    case 0x2420: return L"AirPods Pro (2nd gen USB-C)";
    case 0x0A20: return L"AirPods Max";
    case 0x1F20: return L"AirPods Max (USB-C)";
    case 0x0B20: return L"Powerbeats Pro";
    case 0x1120: return L"Beats Studio Buds";
    case 0x1620: return L"Beats Studio Buds+";
    case 0x1220: return L"Beats Fit Pro";
    default:     return L"AirPods";
    }
}

bool TryReadIBufferBytes(IBuffer* buffer, std::vector<uint8_t>& outBytes) {
    if (!buffer) return false;
    UINT32 len = 0;
    if (FAILED(buffer->get_Length(&len)) || len == 0 || len > 512) return false;

    Windows::Storage::Streams::IBufferByteAccess* byteAccess = nullptr;
    if (FAILED(buffer->QueryInterface(IID_PPV_ARGS(&byteAccess))) || !byteAccess) return false;

    byte* raw = nullptr;
    HRESULT hr = byteAccess->Buffer(&raw);
    if (SUCCEEDED(hr) && raw) {
        outBytes.assign(raw, raw + len);
    }
    byteAccess->Release();
    return SUCCEEDED(hr) && !outBytes.empty();
}

// Parse Apple Continuity Proximity Pairing (Company 0x004C, Type 0x07)
bool ParseAirPodsPayload(const std::vector<uint8_t>& data, uint64_t btAddr, BleTwsRecord& outRec) {
    if (data.size() < 10) return false;
    if (data[0] != 0x07) return false;
    if (data[1] < 0x13) return false; // Proximity pairing length is typically 0x19 (25)

    uint16_t modelId = static_cast<uint16_t>((static_cast<uint16_t>(data[3]) << 8) | data[4]);
    bool flipped = (data[5] & 0x20) != 0;

    uint8_t b6 = data[6];
    uint8_t b7 = data[7];

    int bud1Raw = (b6 >> 4) & 0x0F;
    int bud2Raw = b6 & 0x0F;
    int caseRaw = b7 & 0x0F;
    uint8_t chgFlags = (b7 >> 4) & 0x0F;

    int leftRaw  = flipped ? bud1Raw : bud2Raw;
    int rightRaw = flipped ? bud2Raw : bud1Raw;
    bool leftChg  = flipped ? ((chgFlags & 0x01) != 0) : ((chgFlags & 0x02) != 0);
    bool rightChg = flipped ? ((chgFlags & 0x02) != 0) : ((chgFlags & 0x01) != 0);
    bool caseChg  = (chgFlags & 0x04) != 0;

    auto scaleTen = [](int v) -> int {
        if (v < 0 || v > 10) return -1;
        return (v == 10) ? 100 : (v == 0 ? 5 : v * 10);
    };

    int lPct = scaleTen(leftRaw);
    int rPct = scaleTen(rightRaw);
    int cPct = scaleTen(caseRaw);
    if (lPct < 0 && rPct < 0 && cPct < 0) return false;

    // Apple Continuity Proximity Pairing byte 8 bit 3 (0x08): 0 = lid open, 1 = lid closed
    bool lidOpen = (cPct >= 0) && ((data[8] & 0x08) == 0);
    ULONGLONG now = GetTickCount64();

    outRec.btAddr = btAddr;
    outRec.name = AirPodsModelName(modelId);
    outRec.isAirPods = true;
    outRec.leftPct = lPct;
    outRec.leftChg = leftChg;
    outRec.leftLive = (lPct >= 1 && lPct <= 100);
    outRec.rightPct = rPct;
    outRec.rightChg = rightChg;
    outRec.rightLive = (rPct >= 1 && rPct <= 100);
    outRec.casePct = cPct;
    outRec.caseChg = caseChg;
    outRec.hasCase = (cPct >= 0);
    outRec.lidOpen = lidOpen;
    outRec.lastSeenTick = now;
    outRec.lastLidOpenTick = lidOpen ? now : 0;
    return true;
}

// Parse Google Fast Pair BLE Service Data (UUID 0xFE2C, AD Type 0x16)
bool ParseFastPairServiceData(const std::vector<uint8_t>& sectionData, uint64_t btAddr, BleTwsRecord& outRec) {
    // First 2 bytes are 16-bit UUID 0xFE2C in little-endian: 0x2C, 0xFE
    if (sectionData.size() < 8) return false;
    if (sectionData[0] != 0x2C || sectionData[1] != 0xFE) return false;

    // Fast Pair Account Key Data starts at offset 2:
    // Byte 2: flags (version=0 in bits 7..4, reserved in 3..0)
    // Followed by TLV fields: header byte = (len << 4) | type
    // Battery field: type == 0x3 (show UI) or 0x4 (hide UI), len == 3 -> header == 0x33 or 0x34
    size_t pos = 3;
    while (pos < sectionData.size()) {
        uint8_t hdr = sectionData[pos++];
        uint8_t fieldLen = (hdr >> 4) & 0x0F;
        uint8_t fieldType = hdr & 0x0F;
        if (pos + fieldLen > sectionData.size()) break;

        if ((fieldType == 0x03 || fieldType == 0x04) && fieldLen == 3) {
            uint8_t rawL = sectionData[pos];
            uint8_t rawR = sectionData[pos + 1];
            uint8_t rawC = sectionData[pos + 2];

            int l = rawL & 0x7F;
            int r = rawR & 0x7F;
            int c = rawC & 0x7F;

            int lPct = (l >= 1 && l <= 100) ? l : -1;
            int rPct = (r >= 1 && r <= 100) ? r : -1;
            int cPct = (c >= 1 && c <= 100) ? c : -1;
            if (lPct < 0 && rPct < 0 && cPct < 0) return false;

            // Fast Pair fieldType 0x03 = Show UI (lid open), 0x04 = Hide UI (lid closed/passive)
            bool caseChg = (rawC & 0x80) != 0;
            bool lidOpen = (fieldType == 0x03) && (cPct >= 0);
            ULONGLONG now = GetTickCount64();

            outRec.btAddr = btAddr;
            outRec.name = L"Fast Pair Earbuds";
            outRec.isAirPods = false;
            outRec.leftPct = lPct;
            outRec.leftChg = (rawL & 0x80) != 0;
            outRec.leftLive = (lPct >= 1 && lPct <= 100);
            outRec.rightPct = rPct;
            outRec.rightChg = (rawR & 0x80) != 0;
            outRec.rightLive = (rPct >= 1 && rPct <= 100);
            outRec.casePct = cPct;
            outRec.caseChg = caseChg;
            outRec.hasCase = (cPct >= 0);
            outRec.lidOpen = lidOpen;
            outRec.lastSeenTick = now;
            outRec.lastLidOpenTick = lidOpen ? now : 0;
            return true;
        }
        pos += fieldLen;
    }
    return false;
}

using AdvReceivedHandler = ITypedEventHandler<BluetoothLEAdvertisementWatcher*, BluetoothLEAdvertisementReceivedEventArgs*>;

struct BleSharedState {
    CRITICAL_SECTION cs = {};
    std::map<uint64_t, BleTwsRecord> records;
    HWND notify_hwnd = nullptr;
    std::atomic<bool> stopped{ false };
    std::atomic<bool> suppress_fast_pair_ble{ false };
    std::atomic<uint64_t> exclude_bt_addr{ 0 };

    BleSharedState() {
        InitializeCriticalSection(&cs);
    }

    ~BleSharedState() {
        DeleteCriticalSection(&cs);
    }

    BleSharedState(const BleSharedState&) = delete;
    BleSharedState& operator=(const BleSharedState&) = delete;

    void OnAdvertisementReceived(IBluetoothLEAdvertisementReceivedEventArgs* args) {
        if (!args || stopped.load(std::memory_order_acquire)) return;

        INT16 rssi = -127;
        if (FAILED(args->get_RawSignalStrengthInDBm(&rssi)) || rssi < kMinTwsBleRssiDbm) {
            return;
        }

        UINT64 btAddr = 0;
        args->get_BluetoothAddress(&btAddr);
        if (btAddr == 0) return;

        uint64_t exclAddr = exclude_bt_addr.load(std::memory_order_relaxed);
        if (exclAddr != 0 && btAddr == exclAddr) {
            return;
        }
        bool skipFastPair = suppress_fast_pair_ble.load(std::memory_order_relaxed);

        IBluetoothLEAdvertisement* adv = nullptr;
        if (FAILED(args->get_Advertisement(&adv)) || !adv) return;

        bool updated = false;
        BleTwsRecord rec;

        // 1. AirPodsBle: Apple Manufacturer Data (CompanyId == 0x004C)
        IVector<BluetoothLEManufacturerData*>* mfgList = nullptr;
        if (SUCCEEDED(adv->get_ManufacturerData(&mfgList)) && mfgList) {
            UINT32 count = 0;
            mfgList->get_Size(&count);
            for (UINT32 i = 0; i < count; ++i) {
                IBluetoothLEManufacturerData* item = nullptr;
                if (SUCCEEDED(mfgList->GetAt(i, &item)) && item) {
                    UINT16 compId = 0;
                    if (SUCCEEDED(item->get_CompanyId(&compId)) && compId == 0x004C) {
                        IBuffer* buf = nullptr;
                        if (SUCCEEDED(item->get_Data(&buf)) && buf) {
                            std::vector<uint8_t> bytes;
                            if (TryReadIBufferBytes(buf, bytes) && ParseAirPodsPayload(bytes, btAddr, rec)) {
                                updated = true;
                            }
                            buf->Release();
                        }
                    }
                    item->Release();
                }
                if (updated) break;
            }
            mfgList->Release();
        }

        // 2. FastPairBle: Service Data UUID 0xFE2C (AD Type 0x16) — skipped completely when OppoTws owns connected OPPO/OnePlus buds
        if (!updated && !skipFastPair) {
            IVector<BluetoothLEAdvertisementDataSection*>* secList = nullptr;
            if (SUCCEEDED(adv->get_DataSections(&secList)) && secList) {
                UINT32 count = 0;
                secList->get_Size(&count);
                for (UINT32 i = 0; i < count; ++i) {
                    IBluetoothLEAdvertisementDataSection* sec = nullptr;
                    if (SUCCEEDED(secList->GetAt(i, &sec)) && sec) {
                        BYTE dtype = 0;
                        if (SUCCEEDED(sec->get_DataType(&dtype)) && dtype == 0x16) {
                            IBuffer* buf = nullptr;
                            if (SUCCEEDED(sec->get_Data(&buf)) && buf) {
                                std::vector<uint8_t> bytes;
                                if (TryReadIBufferBytes(buf, bytes) && ParseFastPairServiceData(bytes, btAddr, rec)) {
                                    updated = true;
                                }
                                buf->Release();
                            }
                        }
                        sec->Release();
                    }
                    if (updated) break;
                }
                secList->Release();
            }
        }

        adv->Release();

        if (updated && !stopped.load(std::memory_order_acquire)) {
            bool changed = false;
            HWND notifyTarget = nullptr;
            EnterCriticalSection(&cs);
            if (!stopped.load(std::memory_order_acquire)) {
                auto it = records.find(btAddr);
                if (it == records.end()) {
                    records[btAddr] = std::move(rec);
                    changed = true;
                } else {
                    // Preserve last valid cached readings if a transient packet omits a bud or case (0xFF)
                    auto& prev = it->second;
                    if (rec.leftPct < 1 || rec.leftPct > 100) {
                        rec.leftPct = prev.leftPct;
                        rec.leftChg = false;
                        rec.leftLive = false;
                    }
                    if (rec.rightPct < 1 || rec.rightPct > 100) {
                        rec.rightPct = prev.rightPct;
                        rec.rightChg = false;
                        rec.rightLive = false;
                    }
                    if (rec.casePct < 1 || rec.casePct > 100) {
                        rec.casePct = prev.casePct;
                        rec.caseChg = false;
                        rec.hasCase = prev.hasCase;
                    }
                    if (prev.leftPct != rec.leftPct ||
                        prev.rightPct != rec.rightPct ||
                        prev.casePct != rec.casePct ||
                        prev.leftChg != rec.leftChg ||
                        prev.rightChg != rec.rightChg ||
                        prev.caseChg != rec.caseChg ||
                        prev.leftLive != rec.leftLive ||
                        prev.rightLive != rec.rightLive ||
                        prev.lidOpen != rec.lidOpen) {
                        changed = true;
                    }
                    prev = std::move(rec);
                }
                notifyTarget = notify_hwnd;
            }
            LeaveCriticalSection(&cs);

            if (changed && notifyTarget && !stopped.load(std::memory_order_acquire)) {
                PostMessageW(notifyTarget, WM_APP_BT_UPDATED, 0, 0);
            }
        }
    }
};

// Keep combase.dll pinned once loaded on demand so in-flight WinRT MTA callbacks never run against an unloaded DLL.
HMODULE GetCombaseModuleOnce() {
    static HMODULE s_combase = LoadLibraryExW(L"combase.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return s_combase;
}

} // namespace

struct AdvancedTwsProvider::BleWatcherImpl {
    RoUninitializeFn fn_ro_uninit = nullptr;
    bool ro_initialized = false;
    IBluetoothLEAdvertisementWatcher* watcher = nullptr;
    EventRegistrationToken token = {};
    bool token_registered = false;
    std::shared_ptr<BleSharedState> state = std::make_shared<BleSharedState>();

    class Handler final : public AdvReceivedHandler {
    public:
        explicit Handler(std::shared_ptr<BleSharedState> st) : state_(std::move(st)) {}

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            if (riid == IID_IUnknown || riid == __uuidof(AdvReceivedHandler)) {
                *ppv = static_cast<AdvReceivedHandler*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
        ULONG STDMETHODCALLTYPE Release() override {
            ULONG r = --refs_;
            if (r == 0) delete this;
            return r;
        }

        HRESULT STDMETHODCALLTYPE Invoke(IBluetoothLEAdvertisementWatcher*,
                                         IBluetoothLEAdvertisementReceivedEventArgs* args) override {
            // Shared ownership guarantees BleSharedState (and its CRITICAL_SECTION) outlives any
            // in-flight WinRT MTA threadpool callback even if BleWatcherImpl is stopped & destroyed.
            auto st = state_;
            if (st && args && !st->stopped.load(std::memory_order_acquire)) {
                st->OnAdvertisementReceived(args);
            }
            return S_OK;
        }

    private:
        std::atomic<ULONG> refs_{ 1 };
        std::shared_ptr<BleSharedState> state_;
    };

    BleWatcherImpl() = default;

    ~BleWatcherImpl() {
        Stop();
    }

    bool Start(HWND notifyHwnd) {
        EnterCriticalSection(&state->cs);
        state->notify_hwnd = notifyHwnd;
        LeaveCriticalSection(&state->cs);
        state->stopped.store(false, std::memory_order_release);

        HMODULE combase_dll = GetCombaseModuleOnce();
        if (!combase_dll) return false;

        auto fnRoInit = reinterpret_cast<RoInitializeFn>(GetProcAddress(combase_dll, "RoInitialize"));
        fn_ro_uninit = reinterpret_cast<RoUninitializeFn>(GetProcAddress(combase_dll, "RoUninitialize"));
        auto fnRoGetFactory = reinterpret_cast<RoGetActivationFactoryFn>(GetProcAddress(combase_dll, "RoGetActivationFactory"));
        auto fnCreateStrRef = reinterpret_cast<WindowsCreateStringReferenceFn>(GetProcAddress(combase_dll, "WindowsCreateStringReference"));

        if (!fnRoInit || !fnRoGetFactory || !fnCreateStrRef) {
            Stop();
            return false;
        }

        HRESULT hrInit = fnRoInit(RO_INIT_MULTITHREADED);
        if (SUCCEEDED(hrInit)) {
            ro_initialized = true;
        } else if (hrInit != RPC_E_CHANGED_MODE) {
            Stop();
            return false;
        }

        static constexpr const wchar_t* kClassName =
            L"Windows.Devices.Bluetooth.Advertisement.BluetoothLEAdvertisementWatcher";
        HSTRING_HEADER hdr = {};
        HSTRING hClass = nullptr;
        if (FAILED(fnCreateStrRef(kClassName, static_cast<UINT32>(wcslen(kClassName)), &hdr, &hClass))) {
            Stop();
            return false;
        }

        IActivationFactory* factory = nullptr;
        HRESULT hr = fnRoGetFactory(hClass, IID_PPV_ARGS(&factory));
        if (FAILED(hr) || !factory) {
            Stop();
            return false;
        }

        IInspectable* inst = nullptr;
        hr = factory->ActivateInstance(&inst);
        factory->Release();
        if (FAILED(hr) || !inst) {
            Stop();
            return false;
        }

        hr = inst->QueryInterface(IID_PPV_ARGS(&watcher));
        inst->Release();
        if (FAILED(hr) || !watcher) {
            Stop();
            return false;
        }

        watcher->put_ScanningMode(BluetoothLEScanningMode_Passive);

        auto* handler = new Handler(state);
        hr = watcher->add_Received(handler, &token);
        handler->Release();
        if (FAILED(hr)) {
            Stop();
            return false;
        }
        token_registered = true;

        hr = watcher->Start();
        if (FAILED(hr)) {
            Stop();
            return false;
        }
        return true;
    }

    void Stop() {
        // Mark stopped BEFORE detaching WinRT watcher so any in-flight MTA callback exits immediately.
        state->stopped.store(true, std::memory_order_release);
        EnterCriticalSection(&state->cs);
        state->notify_hwnd = nullptr;
        LeaveCriticalSection(&state->cs);

        if (watcher) {
            watcher->Stop();
            if (token_registered) {
                watcher->remove_Received(token);
                token_registered = false;
            }
            watcher->Release();
            watcher = nullptr;
        }
        if (ro_initialized && fn_ro_uninit) {
            fn_ro_uninit();
            ro_initialized = false;
        }
        fn_ro_uninit = nullptr;
    }

    void SetOppoSuppression(bool suppressFastPair, uint64_t excludeBtAddr) {
        state->suppress_fast_pair_ble.store(suppressFastPair, std::memory_order_relaxed);
        state->exclude_bt_addr.store(excludeBtAddr, std::memory_order_relaxed);
    }

    void EmitDevices(std::vector<BatteryDevice>& outDevices, bool suppressFastPairBle, uint64_t excludeBtAddr) {
        SetOppoSuppression(suppressFastPairBle, excludeBtAddr);
        ULONGLONG now = GetTickCount64();
        EnterCriticalSection(&state->cs);
        for (auto it = state->records.begin(); it != state->records.end(); ) {
            if (now - it->second.lastSeenTick > kBleTwsStaleMs) {
                it = state->records.erase(it);
                continue;
            }
            // Purge colliding BLE records immediately so stale open-lid RPA beacons can never mix with OppoTws
            if ((excludeBtAddr != 0 && it->second.btAddr == excludeBtAddr) ||
                (suppressFastPairBle && !it->second.isAirPods)) {
                it = state->records.erase(it);
                continue;
            }
            const auto& r = it->second;

            wchar_t baseId[64];
            swprintf_s(baseId, L"bt:%012llx", static_cast<unsigned long long>(r.btAddr));

            // Strict rule: ChargingCase is active/lit ONLY when lidOpen (with fresh open-lid beacon) OR isCharging
            bool caseLidOpen = r.lidOpen && (r.lastLidOpenTick != 0) && ((now - r.lastLidOpenTick) <= kBleOpenBeaconTtl);
            bool caseActive = caseLidOpen || r.caseChg;

            auto emitPart = [&](wchar_t role, const wchar_t* suffix, DeviceCategory cat, int pct, bool chg, bool partLive) {
                if (pct < 1 || pct > 100) return;
                BatteryDevice d;
                d.id = std::wstring(baseId) + suffix;
                d.name = r.name;
                d.displayName = r.name;
                d.category = cat;
                d.percent = pct;
                d.isCharging = chg;
                d.connected = true;
                d.live = partLive;
                d.source = BatterySource::BLE;
                d.lastSeenTick = r.lastSeenTick;
                d.isTwsChild = true;
                d.twsRole = role;
                d.lidOpen = caseLidOpen;
                d.btAddress = r.btAddr;
                d.priority = 50;
                outDevices.push_back(std::move(d));
            };

            emitPart(L'L', L":L", DeviceCategory::Earbuds, r.leftPct, r.leftChg, r.leftLive);
            emitPart(L'R', L":R", DeviceCategory::Earbuds, r.rightPct, r.rightChg, r.rightLive);
            if (r.hasCase && r.casePct >= 1 && r.casePct <= 100) {
                emitPart(L'C', L":C", DeviceCategory::ChargingCase, r.casePct, r.caseChg, caseActive);
            }
            ++it;
        }
        LeaveCriticalSection(&state->cs);
    }
};

AdvancedTwsProvider::AdvancedTwsProvider() {
    InitializeCriticalSection(&cs_);
}

AdvancedTwsProvider::~AdvancedTwsProvider() {
    Shutdown();
    DeleteCriticalSection(&cs_);
}

void AdvancedTwsProvider::Configure(bool enabled, HWND notifyHwnd, const PersistedConfig& initialCfg) {
    if (!enabled) {
        EnterCriticalSection(&cs_);
        notify_hwnd_ = notifyHwnd;
        LeaveCriticalSection(&cs_);
        Shutdown();
        return;
    }

    EnterCriticalSection(&cs_);
    notify_hwnd_ = notifyHwnd;
    if (enabled_.load(std::memory_order_acquire)) {
        LeaveCriticalSection(&cs_);
        return;
    }

    enabled_.store(true, std::memory_order_release);
    oppo_monitor_ = std::make_shared<OppoBtMonitor>();
    oppo_monitor_->Start(notifyHwnd, initialCfg);

    ble_watcher_ = std::make_unique<BleWatcherImpl>();
    ble_watcher_->SetOppoSuppression(oppo_monitor_->IsOppoSessionActive(), oppo_monitor_->GetDiscoveredMac());
    ble_watcher_->Start(notifyHwnd);
    LeaveCriticalSection(&cs_);
}

void AdvancedTwsProvider::RequestImmediatePoll() {
    EnterCriticalSection(&cs_);
    if (enabled_.load(std::memory_order_acquire) && oppo_monitor_) {
        oppo_monitor_->RequestImmediatePoll();
    }
    LeaveCriticalSection(&cs_);
}

uint64_t AdvancedTwsProvider::GetDiscoveredOppoMac() const {
    uint64_t mac = 0;
    EnterCriticalSection(&cs_);
    if (enabled_.load(std::memory_order_acquire) && oppo_monitor_) {
        mac = oppo_monitor_->GetDiscoveredMac();
    }
    LeaveCriticalSection(&cs_);
    return mac;
}

void AdvancedTwsProvider::Poll(std::vector<BatteryDevice>& outDevices) {
    EnterCriticalSection(&cs_);
    if (!enabled_.load(std::memory_order_acquire)) {
        LeaveCriticalSection(&cs_);
        return;
    }

    ULONGLONG now = GetTickCount64();

    // 1. OppoTws (OPOv1 RFCOMM + FastPair RFCOMM)
    bool suppressFastPair = false;
    uint64_t oppoMac = 0;
    if (oppo_monitor_) {
        BatterySnapshot tmp = {};
        oppo_monitor_->ReadState(tmp);
        uint64_t mac = oppo_monitor_->GetDiscoveredMac();
        oppoMac = mac;
        suppressFastPair = oppo_monitor_->IsOppoSessionActive() || !oppo_monitor_->IsInitialScanDone();

        if (tmp.bt_found && tmp.bt_is_tws_split &&
            (tmp.bt_connected || tmp.bt_rfcomm_live)) {
            suppressFastPair = true;
            std::wstring baseName = (tmp.bt_name[0] != L'\0') ? tmp.bt_name : L"OPPO Enco";
            wchar_t baseId[64];
            if (mac != 0) swprintf_s(baseId, L"bt:%012llx", static_cast<unsigned long long>(mac));
            else wcscpy_s(baseId, L"bt:oppo");

            auto emitOppoPart = [&](wchar_t role, const wchar_t* suffix, DeviceCategory cat, const RingItemState& st) {
                if (st.pct < 1 || st.pct > 100) return;
                bool isCase = (cat == DeviceCategory::ChargingCase);
                BatteryDevice d;
                d.id = std::wstring(baseId) + suffix;
                d.name = baseName;
                d.displayName = baseName;
                d.category = cat;
                d.percent = st.pct;
                d.isCharging = st.charging;
                d.connected = tmp.bt_connected || tmp.bt_rfcomm_live;
                d.live = isCase ? tmp.case_box.live : st.live;
                d.source = BatterySource::Bluetooth;
                d.lastSeenTick = now;
                d.isTwsChild = true;
                d.twsRole = role;
                d.lidOpen = isCase ? tmp.case_lid_open : false;
                d.inEar = isCase ? false : st.in_ear;
                d.outOfCase = isCase ? false : st.out_of_case;
                d.btAddress = mac;
                d.priority = 55;
                outDevices.push_back(std::move(d));
            };

            emitOppoPart(L'L', L":L", DeviceCategory::Earbuds, tmp.left_bud);
            emitOppoPart(L'R', L":R", DeviceCategory::Earbuds, tmp.right_bud);
            // Never inject a ghost ChargingCase row if case has never reported a valid percentage
            if (tmp.case_box.pct >= 1 && tmp.case_box.pct <= 100) {
                emitOppoPart(L'C', L":C", DeviceCategory::ChargingCase, tmp.case_box);
            }
        }
    }

    // 2. AirPodsBle & FastPairBle advertisements (suppress FastPairBle when OppoTws owns the connected OPPO/OnePlus earbuds)
    if (ble_watcher_) {
        ble_watcher_->EmitDevices(outDevices, suppressFastPair, oppoMac);
    }
    LeaveCriticalSection(&cs_);
}

void AdvancedTwsProvider::Shutdown() {
    std::unique_ptr<BleWatcherImpl> oldWatcher;
    std::shared_ptr<OppoBtMonitor> oldOppo;

    EnterCriticalSection(&cs_);
    enabled_.store(false, std::memory_order_release);
    oldWatcher = std::move(ble_watcher_);
    oldOppo = std::move(oppo_monitor_);
    LeaveCriticalSection(&cs_);

    if (oldWatcher) {
        oldWatcher->Stop();
        oldWatcher.reset();
    }
    if (oldOppo) {
        oldOppo->Stop();
        oldOppo.reset();
    }
}
