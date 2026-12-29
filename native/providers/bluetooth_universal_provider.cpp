#include "bluetooth_universal_provider.h"
#include <setupapi.h>
#include <cfgmgr32.h>
#include <devpkey.h>
#include <cstdio>
#include <cwchar>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "cfgmgr32.lib")

namespace {

// {104EA319-6EE2-4701-BD47-8DDBF425BBE5}, pid 2: DEVPKEY_Bluetooth_Battery
constexpr DEVPROPKEY kPkeyBtBattery = {
    { 0x104EA319, 0x6EE2, 0x4701, { 0xBD, 0x47, 0x8D, 0xDB, 0xF4, 0x25, 0xBB, 0xE5 } }, 2
};

// {83DA6326-97A6-4088-9453-A1923F573B29}, pid 15: DEVPKEY_Device_IsConnected
constexpr DEVPROPKEY kPkeyDevIsConnected = {
    { 0x83DA6326, 0x97A6, 0x4088, { 0x94, 0x53, 0xA1, 0x92, 0x3F, 0x57, 0x3B, 0x29 } }, 15
};

// {2BD67D8B-8BEB-48D5-87E0-6CDA3428040A}, pid 1: DEVPKEY_Bluetooth_DeviceAddress
constexpr DEVPROPKEY kPkeyBtDevAddress = {
    { 0x2BD67D8B, 0x8BEB, 0x48D5, { 0x87, 0xE0, 0x6C, 0xDA, 0x34, 0x28, 0x04, 0x0A } }, 1
};

// {2BD67D8B-8BEB-48D5-87E0-6CDA3428040A}, pid 10: DEVPKEY_Bluetooth_ClassOfDevice
constexpr DEVPROPKEY kPkeyBtClassOfDevice = {
    { 0x2BD67D8B, 0x8BEB, 0x48D5, { 0x87, 0xE0, 0x6C, 0xDA, 0x34, 0x28, 0x04, 0x0A } }, 10
};

std::wstring CleanBtProfileSuffixes(std::wstring s) {
    s = BtTrimW(s);
    static const wchar_t* kSuffixes[] = {
        L" Hands-Free AG Audio",
        L" Hands-Free AG",
        L" Hands-Free",
        L" Stereo",
        L" Avrcp Transport",
        L" Transporte AVRCP",
        L" Audio"
    };
    for (const wchar_t* suf : kSuffixes) {
        size_t slen = wcslen(suf);
        if (s.size() > slen) {
            std::wstring tail = s.substr(s.size() - slen);
            if (_wcsicmp(tail.c_str(), suf) == 0) {
                s.resize(s.size() - slen);
                s = BtTrimW(s);
                break;
            }
        }
    }
    return s;
}

bool IsHex12(const wchar_t* p) {
    for (int i = 0; i < 12; ++i) {
        if (!iswxdigit(p[i])) return false;
    }
    return true;
}

uint64_t ExtractMacFromInstanceId(const wchar_t* instId) {
    if (!instId) return 0;

    // 1. DEV_XXXXXXXXXXXX (Classic & BLE root devnodes)
    const wchar_t* devTag = wcsstr(instId, L"DEV_");
    if (devTag && wcslen(devTag) >= 16 && IsHex12(devTag + 4)) {
        wchar_t hex[13] = {};
        wcsncpy_s(hex, devTag + 4, 12);
        uint64_t v = wcstoull(hex, nullptr, 16);
        if (v != 0) return v;
    }

    // 2. BTHENUM service nodes: ...&XXXXXXXXXXXX_C00000000
    const wchar_t* cTag = wcsstr(instId, L"_C00000000");
    if (cTag && (cTag - instId) >= 12 && IsHex12(cTag - 12)) {
        wchar_t hex[13] = {};
        wcsncpy_s(hex, cTag - 12, 12);
        uint64_t v = wcstoull(hex, nullptr, 16);
        if (v != 0) return v;
    }

    // 3. BTHLEDEVICE\{0000180f-...}_DEV_VID&... or _XXXXXXXXXXXX
    const wchar_t* p = instId;
    while (*p) {
        if (*p == L'_' || *p == L'&') {
            if (wcslen(p + 1) >= 12 && IsHex12(p + 1)) {
                wchar_t next = p[13];
                if (next == L'\0' || next == L'\\' || next == L'_' || next == L'&') {
                    wchar_t hex[13] = {};
                    wcsncpy_s(hex, p + 1, 12);
                    uint64_t v = wcstoull(hex, nullptr, 16);
                    if (v != 0 && v != 0x0000180F0000ULL) return v;
                }
            }
        }
        ++p;
    }
    return 0;
}

bool GetCmStringProp(DEVINST dn, const DEVPROPKEY& key, std::wstring& out) {
    DEVPROPTYPE pt = 0;
    ULONG sz = 0;
    CONFIGRET cr = CM_Get_DevNode_PropertyW(dn, &key, &pt, nullptr, &sz, 0);
    if (cr != CR_BUFFER_SMALL || sz == 0 || pt != DEVPROP_TYPE_STRING) return false;
    std::vector<wchar_t> buf(sz / sizeof(wchar_t) + 1, 0);
    cr = CM_Get_DevNode_PropertyW(dn, &key, &pt, reinterpret_cast<PBYTE>(buf.data()), &sz, 0);
    if (cr != CR_SUCCESS) return false;
    out = buf.data();
    return !out.empty();
}

bool GetCmByteProp(DEVINST dn, const DEVPROPKEY& key, BYTE& out) {
    DEVPROPTYPE pt = 0;
    ULONG sz = sizeof(out);
    CONFIGRET cr = CM_Get_DevNode_PropertyW(dn, &key, &pt, &out, &sz, 0);
    return (cr == CR_SUCCESS);
}

bool GetCmUint32Prop(DEVINST dn, const DEVPROPKEY& key, uint32_t& out) {
    DEVPROPTYPE pt = 0;
    ULONG sz = sizeof(out);
    CONFIGRET cr = CM_Get_DevNode_PropertyW(dn, &key, &pt, reinterpret_cast<PBYTE>(&out), &sz, 0);
    return (cr == CR_SUCCESS && pt == DEVPROP_TYPE_UINT32);
}

struct BtContainerAcc {
    GUID containerId = {};
    bool hasContainerId = false;
    uint64_t mac = 0;
    std::wstring rootName;
    std::wstring cleanName;
    int battery = -1;
    bool connectedKnown = false;
    bool connected = false;
    bool gattBatteryPresent = false;
    bool isBle = false;
    uint32_t classOfDevice = 0;
    bool hasMouseClass = false;
    bool hasKeyboardClass = false;
    bool hasAudioClass = false;
    bool hasGamepadClass = false;
};

DeviceCategory ClassifyBtDevice(const BtContainerAcc& acc, const std::wstring& name) {
    std::wstring low = BtToLowerW(name);

    // 1. Explicit name heuristics (handles multi-profile devices accurately)
    if (low.find(L"airpods") != std::wstring::npos ||
        low.find(L"earbud") != std::wstring::npos ||
        low.find(L"buds") != std::wstring::npos ||
        low.find(L"enco") != std::wstring::npos ||
        low.find(L"freebuds") != std::wstring::npos ||
        low.find(L"wf-1000") != std::wstring::npos ||
        low.find(L"pods") != std::wstring::npos) {
        return DeviceCategory::Earbuds;
    }
    if (low.find(L"mouse") != std::wstring::npos ||
        low.find(L"ratón") != std::wstring::npos ||
        low.find(L"mx master") != std::wstring::npos ||
        low.find(L"mx anywhere") != std::wstring::npos ||
        low.find(L"superlight") != std::wstring::npos ||
        low.find(L"viper") != std::wstring::npos ||
        low.find(L"deathadder") != std::wstring::npos ||
        low.find(L"vxe") != std::wstring::npos ||
        low.find(L"atk ") != std::wstring::npos) {
        return DeviceCategory::Mouse;
    }
    if (low.find(L"keyboard") != std::wstring::npos ||
        low.find(L"teclado") != std::wstring::npos ||
        low.find(L"keychron") != std::wstring::npos ||
        low.find(L"mx keys") != std::wstring::npos ||
        low.find(L"k380") != std::wstring::npos) {
        return DeviceCategory::Keyboard;
    }
    if (low.find(L"xbox") != std::wstring::npos ||
        low.find(L"dualsense") != std::wstring::npos ||
        low.find(L"dualshock") != std::wstring::npos ||
        low.find(L"wireless controller") != std::wstring::npos ||
        low.find(L"pro controller") != std::wstring::npos ||
        low.find(L"gamepad") != std::wstring::npos) {
        return DeviceCategory::Gamepad;
    }
    if (low.find(L"headphone") != std::wstring::npos ||
        low.find(L"headset") != std::wstring::npos ||
        low.find(L"auricular") != std::wstring::npos ||
        low.find(L"wh-1000") != std::wstring::npos ||
        low.find(L"speaker") != std::wstring::npos ||
        low.find(L"soundbar") != std::wstring::npos ||
        low.find(L"bose") != std::wstring::npos ||
        low.find(L"jbl") != std::wstring::npos ||
        low.find(L"arctis") != std::wstring::npos) {
        return DeviceCategory::Headphones;
    }

    // 2. Bluetooth Class of Device (CoD)
    if (acc.classOfDevice != 0) {
        uint32_t major = (acc.classOfDevice >> 8) & 0x1F;
        uint32_t minor = (acc.classOfDevice >> 2) & 0x3F;
        if (major == 0x05) { // Peripheral
            if ((minor & 0x30) == 0x20) return DeviceCategory::Mouse;
            if ((minor & 0x30) == 0x10) return DeviceCategory::Keyboard;
            if ((minor & 0x0F) == 0x01 || (minor & 0x0F) == 0x02) return DeviceCategory::Gamepad;
        } else if (major == 0x04) { // Audio/Video
            return DeviceCategory::Headphones;
        }
    }

    // 3. PnP Device Classes seen in this container
    if (acc.hasGamepadClass) return DeviceCategory::Gamepad;
    if (acc.hasMouseClass) return DeviceCategory::Mouse;
    if (acc.hasKeyboardClass) return DeviceCategory::Keyboard;
    if (acc.hasAudioClass) return DeviceCategory::Headphones;

    return DeviceCategory::Other;
}

bool IsGenericGattNodeName(const std::wstring& s) {
    std::wstring low = BtToLowerW(BtTrimW(s));
    return low.empty() ||
           low.find(L"battery service") != std::wstring::npos ||
           low.find(L"gatt") != std::wstring::npos ||
           low.find(L"bluetooth low energy") != std::wstring::npos ||
           low.find(L"generic attribute") != std::wstring::npos ||
           low.find(L"generic access") != std::wstring::npos ||
           low.find(L"device information") != std::wstring::npos;
}

} // namespace

void BluetoothUniversalProvider::Poll(std::vector<BatteryDevice>& outDevices) {
    static const wchar_t* kEnumerators[] = {
        L"BTHENUM",
        L"BTHLE",
        L"BTHLEDEVICE"
    };

    std::vector<BtContainerAcc> accs;

    auto findOrCreateAcc = [&](const GUID& cid, bool hasCid, uint64_t mac) -> BtContainerAcc& {
        for (auto& item : accs) {
            if (hasCid && item.hasContainerId && IsEqualGUID(item.containerId, cid)) {
                if (mac != 0 && item.mac == 0) item.mac = mac;
                return item;
            }
            if (mac != 0 && item.mac == mac) {
                if (hasCid && !item.hasContainerId) {
                    item.containerId = cid;
                    item.hasContainerId = true;
                }
                return item;
            }
        }
        BtContainerAcc fresh;
        fresh.containerId = cid;
        fresh.hasContainerId = hasCid;
        fresh.mac = mac;
        accs.push_back(std::move(fresh));
        return accs.back();
    };

    for (const wchar_t* enumerator : kEnumerators) {
        HDEVINFO hDev = SetupDiGetClassDevsW(nullptr, enumerator, nullptr, DIGCF_ALLCLASSES);
        if (hDev == INVALID_HANDLE_VALUE) continue;

        bool enumIsBle = (_wcsicmp(enumerator, L"BTHLE") == 0 || _wcsicmp(enumerator, L"BTHLEDEVICE") == 0);

        SP_DEVINFO_DATA devInfo = {};
        devInfo.cbSize = sizeof(devInfo);
        for (DWORD i = 0; SetupDiEnumDeviceInfo(hDev, i, &devInfo); ++i) {
            DEVPROPTYPE pt = 0;
            DWORD req = 0;

            wchar_t instId[512] = {};
            if (!SetupDiGetDevicePropertyW(hDev, &devInfo, &DEVPKEY_Device_InstanceId,
                    &pt, reinterpret_cast<PBYTE>(instId), sizeof(instId), &req, 0)) {
                continue;
            }

            GUID cid = {};
            bool hasCid = (SetupDiGetDevicePropertyW(hDev, &devInfo, &DEVPKEY_Device_ContainerId,
                    &pt, reinterpret_cast<PBYTE>(&cid), sizeof(cid), &req, 0) != FALSE);

            uint64_t mac = ExtractMacFromInstanceId(instId);
            wchar_t addrStr[64] = {};
            if (mac == 0 && SetupDiGetDevicePropertyW(hDev, &devInfo, &kPkeyBtDevAddress,
                    &pt, reinterpret_cast<PBYTE>(addrStr), sizeof(addrStr), &req, 0)) {
                uint64_t m = wcstoull(addrStr, nullptr, 16);
                if (m != 0) mac = m;
            }

            if (!hasCid && mac == 0) continue;

            BtContainerAcc& acc = findOrCreateAcc(cid, hasCid, mac);
            if (enumIsBle) acc.isBle = true;

            BYTE present = 0;
            SetupDiGetDevicePropertyW(hDev, &devInfo, &DEVPKEY_Device_IsPresent, &pt, &present, sizeof(present), &req, 0);

            BYTE isConn = 0;
            bool gotConn = (SetupDiGetDevicePropertyW(hDev, &devInfo, &kPkeyDevIsConnected,
                    &pt, &isConn, sizeof(isConn), &req, 0) != FALSE);

            uint32_t cod = 0;
            if (SetupDiGetDevicePropertyW(hDev, &devInfo, &kPkeyBtClassOfDevice,
                    &pt, reinterpret_cast<PBYTE>(&cod), sizeof(cod), &req, 0) &&
                pt == DEVPROP_TYPE_UINT32 && cod != 0) {
                acc.classOfDevice = cod;
            }

            wchar_t cls[64] = {};
            SetupDiGetDevicePropertyW(hDev, &devInfo, &DEVPKEY_Device_Class,
                &pt, reinterpret_cast<PBYTE>(cls), sizeof(cls), &req, 0);
            if (_wcsicmp(cls, L"Mouse") == 0) acc.hasMouseClass = true;
            else if (_wcsicmp(cls, L"Keyboard") == 0) acc.hasKeyboardClass = true;
            else if (_wcsicmp(cls, L"AudioEndpoint") == 0 || _wcsicmp(cls, L"MEDIA") == 0) acc.hasAudioClass = true;
            else if (_wcsicmp(cls, L"XboxComposite") == 0) acc.hasGamepadClass = true;

            wchar_t fname[256] = {};
            if (!SetupDiGetDevicePropertyW(hDev, &devInfo, &DEVPKEY_Device_FriendlyName,
                    &pt, reinterpret_cast<PBYTE>(fname), sizeof(fname), &req, 0) || fname[0] == L'\0') {
                SetupDiGetDevicePropertyW(hDev, &devInfo, &DEVPKEY_NAME,
                    &pt, reinterpret_cast<PBYTE>(fname), sizeof(fname), &req, 0);
            }

            bool isRootNode = (_wcsnicmp(instId, L"BTHENUM\\DEV_", 12) == 0 ||
                               _wcsnicmp(instId, L"BTHLE\\DEV_", 10) == 0);
            std::wstring lowInst = BtToLowerW(instId);
            bool isGattBatterySvc = (lowInst.find(L"0000180f") != std::wstring::npos);

            if (isRootNode) {
                if (fname[0] != L'\0' && !IsGenericGattNodeName(fname)) {
                    acc.rootName = BtTrimW(fname);
                }
                if (gotConn) {
                    acc.connectedKnown = true;
                    if (present && isConn) acc.connected = true;
                }
            } else if (gotConn && present && isConn) {
                acc.connectedKnown = true;
                acc.connected = true;
            }

            BYTE bat = 255;
            if (SetupDiGetDevicePropertyW(hDev, &devInfo, &kPkeyBtBattery,
                    &pt, &bat, sizeof(bat), &req, 0) &&
                pt == DEVPROP_TYPE_BYTE && bat <= 100) {
                if (acc.battery < 0 || present) {
                    acc.battery = static_cast<int>(bat);
                }
                if (isGattBatterySvc && present) {
                    ULONG status = 0, problem = 0;
                    if (CM_Get_DevNode_Status(&status, &problem, devInfo.DevInst, 0) == CR_SUCCESS &&
                        (status & DN_STARTED) != 0) {
                        acc.gattBatteryPresent = true;
                    }
                }

                if (fname[0] != L'\0' && !IsGenericGattNodeName(fname) && acc.cleanName.empty()) {
                    acc.cleanName = CleanBtProfileSuffixes(fname);
                }

                // If this is a GATT Battery Service node or has a generic name, climb parents via CfgMgr32
                if (acc.rootName.empty() && (isGattBatterySvc || IsGenericGattNodeName(fname))) {
                    DEVINST cur = devInfo.DevInst;
                    for (int depth = 0; depth < 4; ++depth) {
                        DEVINST parent = 0;
                        if (CM_Get_Parent(&parent, cur, 0) != CR_SUCCESS || parent == 0) break;
                        cur = parent;

                        std::wstring pInst;
                        if (GetCmStringProp(cur, DEVPKEY_Device_InstanceId, pInst)) {
                            if (acc.mac == 0) {
                                uint64_t pm = ExtractMacFromInstanceId(pInst.c_str());
                                if (pm != 0) acc.mac = pm;
                            }
                            if (acc.mac == 0) {
                                std::wstring pAddr;
                                if (GetCmStringProp(cur, kPkeyBtDevAddress, pAddr)) {
                                    uint64_t pm = wcstoull(pAddr.c_str(), nullptr, 16);
                                    if (pm != 0) acc.mac = pm;
                                }
                            }
                        }

                        uint32_t pCod = 0;
                        if (acc.classOfDevice == 0 && GetCmUint32Prop(cur, kPkeyBtClassOfDevice, pCod) && pCod != 0) {
                            acc.classOfDevice = pCod;
                        }

                        BYTE pConn = 0;
                        if (!acc.connectedKnown && GetCmByteProp(cur, kPkeyDevIsConnected, pConn)) {
                            acc.connectedKnown = true;
                            if (pConn) acc.connected = true;
                        }

                        std::wstring pName;
                        if (!GetCmStringProp(cur, DEVPKEY_Device_FriendlyName, pName)) {
                            GetCmStringProp(cur, DEVPKEY_NAME, pName);
                        }
                        if (!pName.empty() && !IsGenericGattNodeName(pName)) {
                            acc.rootName = CleanBtProfileSuffixes(pName);
                            break;
                        }
                    }
                }
            } else if (fname[0] != L'\0' && !IsGenericGattNodeName(fname) && acc.cleanName.empty()) {
                acc.cleanName = CleanBtProfileSuffixes(fname);
            }
        }
        SetupDiDestroyDeviceInfoList(hDev);
    }

    ULONGLONG now = GetTickCount64();
    for (const auto& acc : accs) {
        bool isConnected = acc.connected || (!acc.connectedKnown && acc.gattBatteryPresent);
        if (!isConnected) continue;
        if (acc.battery < 0 || acc.battery > 100) continue;

        std::wstring finalName = !acc.rootName.empty() ? acc.rootName :
                                 (!acc.cleanName.empty() ? acc.cleanName : L"Bluetooth Device");

        wchar_t idBuf[96] = {};
        if (acc.mac != 0) {
            swprintf_s(idBuf, L"bt:%012llx", static_cast<unsigned long long>(acc.mac));
        } else {
            swprintf_s(idBuf, L"bt:%08lx%04x%04x",
                acc.containerId.Data1, acc.containerId.Data2, acc.containerId.Data3);
        }

        BatteryDevice dev;
        dev.id = idBuf;
        dev.name = finalName;
        dev.displayName = finalName;
        dev.category = ClassifyBtDevice(acc, finalName);
        dev.percent = acc.battery;
        dev.isCharging = false;
        dev.voltageMv = 0;
        dev.connected = true;
        dev.live = true;
        dev.source = acc.isBle ? BatterySource::BLE : BatterySource::Bluetooth;
        dev.lastSeenTick = now;
        dev.btAddress = acc.mac;
        dev.priority = 10;

        outDevices.push_back(std::move(dev));
    }
}
