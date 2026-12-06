// BluetoothTrayIcon - a Bluetooth notification-area icon for replacement taskbars
// such as RetroBar, where the Windows 11 Bluetooth quick-settings flyout cannot
// be opened.
//
//  - Icon shows Bluetooth off / on / a device connected.
//  - Left-click: paired devices. Audio devices (headphones, speakers, earbuds)
//    connect or disconnect on click; other devices open Settings.
//  - Turn Bluetooth on / off, add a device, send / receive files.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>       // GET_X_LPARAM / GET_Y_LPARAM
#include <shellapi.h>
#include <dbt.h>            // DBT_DEVNODES_CHANGED
#include <mmdeviceapi.h>
#include <devicetopology.h> // IDeviceTopology, IKsControl
#include <ks.h>
#include <ksmedia.h>        // KSPROPSETID_BtAudio

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Devices.Radios.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "resource.h"

using namespace winrt;
using namespace winrt::Windows::Devices::Enumeration;
using namespace winrt::Windows::Devices::Radios;
using winrt::Windows::Devices::Bluetooth::BluetoothDevice;
using winrt::Windows::Devices::Bluetooth::BluetoothLEDevice;
using winrt::Windows::Foundation::IInspectable;
using winrt::Windows::Foundation::IReference;
using winrt::Windows::Foundation::Collections::IMapView;

// =============================================================================
// Constants
// =============================================================================

constexpr UINT WM_TRAY_CALLBACK   = WM_APP + 1;
constexpr UINT WM_RECOMPUTE       = WM_APP + 2;
constexpr UINT WM_ACTION_DONE     = WM_APP + 3;   // lParam = ActionResult*, receiver deletes it
constexpr UINT WM_RADIO_FAILED    = WM_APP + 4;
constexpr UINT WM_WATCHER_STOPPED = WM_APP + 5;

constexpr UINT_PTR kDevChangeTimerId   = 1;   // debounce WM_DEVICECHANGE
constexpr UINT_PTR kWatcherRestartId   = 2;
constexpr UINT     kDevChangeDelayMs   = 1500;
constexpr UINT     kWatcherRestartMs   = 3000;

constexpr UINT kTrayIconId = 1;

constexpr wchar_t kWindowClassName[] = L"BluetoothTrayHiddenWindow";
constexpr wchar_t kAppMutexName[]    = L"Local\\BluetoothTray-{6b1f0c52-8d47-4e0a-9f3e-2c5d7a81b694}";

// Container ID of an audio endpoint. Same value as PKEY_Device_ContainerId;
// defined here so we do not need initguid.h tricks.
static const PROPERTYKEY kPkeyContainerId = {
    { 0x8c7ed206, 0x3f8a, 0x4827, { 0xb3, 0xab, 0xae, 0x9e, 0x1f, 0xae, 0xfc, 0x6c } }, 2 };
static const PROPERTYKEY kPkeyFriendlyName = {   // PKEY_Device_FriendlyName
    { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14 };

// =============================================================================
// State types
// =============================================================================

enum class RadioUi : int {
    Unknown  = 0,   // not looked up yet
    None     = 1,   // no Bluetooth radio
    On       = 2,
    Off      = 3,   // turned off in software
    Disabled = 4,   // airplane mode / hardware switch / firmware
};

struct BtDevice {
    std::wstring id;            // association endpoint id
    std::wstring name;
    GUID         container{};
    bool         hasContainer = false;
    bool         connected    = false;
    bool         le           = false;
};

// What the icon and tooltip show. Compared so the icon is only touched on change.
struct TrayState {
    RadioUi                   radio = RadioUi::Unknown;
    std::vector<std::wstring> connectedNames;
    bool operator==(const TrayState& o) const {
        return radio == o.radio && connectedNames == o.connectedNames;
    }
    bool operator!=(const TrayState& o) const { return !(*this == o); }
};

// A device as shown in the menu (endpoints merged by container).
struct MenuDevice {
    std::wstring name;
    GUID         container{};
    bool         hasContainer = false;
    bool         connected    = false;
    bool         audio        = false;
};

enum class BtAction { Connect, Disconnect };

struct ActionResult {
    std::wstring name;
    BtAction     action;
    int          filters;   // KS filters found for the device
    int          ok;        // how many accepted the request
    HRESULT      lastError;
};

// =============================================================================
// Globals
// =============================================================================

namespace g {
    HINSTANCE hInstance         = nullptr;
    HWND      hWnd              = nullptr;
    UINT      taskbarCreatedMsg = 0;
    bool      exiting           = false;

    // Paired devices, fed by the DeviceWatcher on thread-pool threads.
    std::mutex                       devMutex;
    std::map<std::wstring, BtDevice> devices;
    DeviceWatcher                    watcher{ nullptr };

    // Bluetooth radio. Looked up and toggled on worker threads.
    std::mutex           radioMutex;
    Radio                radio{ nullptr };
    winrt::event_token   radioToken{};
    std::atomic<int>     radioState{ static_cast<int>(RadioUi::Unknown) };
    std::atomic<bool>    radioBusy{ false };

    TrayState currentState;
    HICON     currentIcon = nullptr;
    bool      stateValid  = false;

    // Connect / disconnect in progress (UI thread only).
    std::wstring pendingName;
    BtAction     pendingAction = BtAction::Connect;
}

static void PostToUi(UINT msg, WPARAM w = 0, LPARAM l = 0) {
    if (g::hWnd) PostMessageW(g::hWnd, msg, w, l);
}

static RadioUi MapRadioState(RadioState s) {
    switch (s) {
        case RadioState::On:       return RadioUi::On;
        case RadioState::Off:      return RadioUi::Off;
        case RadioState::Disabled: return RadioUi::Disabled;
        default:                   return RadioUi::Unknown;
    }
}

static RadioUi CurrentRadio() { return static_cast<RadioUi>(g::radioState.load()); }

static std::wstring GuidToString(const GUID& id) {
    wchar_t buf[64] = {};
    StringFromGUID2(id, buf, 64);
    return buf;
}

// =============================================================================
// Radio (Windows.Devices.Radios) - all blocking calls run on worker threads
// =============================================================================

// Finds the Bluetooth radio and subscribes to its state. Safe to call often:
// a newer lookup simply replaces the older one.
static void RefreshRadioAsync() {
    std::thread([] {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        try {
            Radio found{ nullptr };
            for (const auto& r : Radio::GetRadiosAsync().get()) {
                if (r.Kind() == RadioKind::Bluetooth) { found = r; break; }
            }
            std::lock_guard<std::mutex> lk(g::radioMutex);
            if (g::radio) {
                g::radio.StateChanged(g::radioToken);
                g::radio = nullptr;
            }
            if (found) {
                g::radioToken = found.StateChanged([](const Radio& sender, const IInspectable&) {
                    g::radioState = static_cast<int>(MapRadioState(sender.State()));
                    PostToUi(WM_RECOMPUTE);
                });
                g::radioState = static_cast<int>(MapRadioState(found.State()));
                g::radio = found;
            } else {
                g::radioState = static_cast<int>(RadioUi::None);
            }
        } catch (...) {
            g::radioState = static_cast<int>(RadioUi::None);
        }
        PostToUi(WM_RECOMPUTE);
    }).detach();
}

static void SetRadioAsync(bool on) {
    if (g::radioBusy.exchange(true)) return;   // one toggle at a time
    std::thread([on] {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        bool ok = false;
        try {
            Radio r{ nullptr };
            {
                std::lock_guard<std::mutex> lk(g::radioMutex);
                r = g::radio;
            }
            if (r && Radio::RequestAccessAsync().get() == RadioAccessStatus::Allowed) {
                ok = r.SetStateAsync(on ? RadioState::On : RadioState::Off).get()
                     == RadioAccessStatus::Allowed;
            }
        } catch (...) {
            ok = false;
        }
        g::radioBusy = false;
        if (!ok) PostToUi(WM_RADIO_FAILED);
        PostToUi(WM_RECOMPUTE);
    }).detach();
}

// =============================================================================
// Paired devices (DeviceWatcher over Bluetooth association endpoints)
// =============================================================================

static constexpr wchar_t kPropConnected[] = L"System.Devices.Aep.IsConnected";
static constexpr wchar_t kPropContainer[] = L"System.Devices.Aep.ContainerId";

static void ApplyProps(BtDevice& d, const IMapView<hstring, IInspectable>& props) {
    if (!props) return;
    if (auto v = props.TryLookup(kPropConnected)) {
        d.connected = winrt::unbox_value_or<bool>(v, false);
    }
    if (auto v = props.TryLookup(kPropContainer)) {
        if (auto ref = v.try_as<IReference<winrt::guid>>()) {
            winrt::guid gid = ref.Value();
            static_assert(sizeof(gid) == sizeof(GUID), "guid size");
            memcpy(&d.container, &gid, sizeof(GUID));
            d.hasContainer = true;
        }
    }
}

static void StartWatcher() {
    if (g::watcher) return;
    try {
        std::wstring aqs = L"(";
        aqs += BluetoothDevice::GetDeviceSelectorFromPairingState(true).c_str();
        aqs += L") OR (";
        aqs += BluetoothLEDevice::GetDeviceSelectorFromPairingState(true).c_str();
        aqs += L")";

        auto props = winrt::single_threaded_vector<hstring>({ kPropConnected, kPropContainer });
        g::watcher = DeviceInformation::CreateWatcher(aqs, props,
                                                      DeviceInformationKind::AssociationEndpoint);

        g::watcher.Added([](const DeviceWatcher&, const DeviceInformation& di) {
            BtDevice d;
            d.id   = di.Id().c_str();
            d.name = di.Name().c_str();
            d.le   = d.id.rfind(L"BluetoothLE#", 0) == 0;
            ApplyProps(d, di.Properties());
            {
                std::lock_guard<std::mutex> lk(g::devMutex);
                g::devices[d.id] = std::move(d);
            }
            PostToUi(WM_RECOMPUTE);
        });
        g::watcher.Updated([](const DeviceWatcher&, const DeviceInformationUpdate& u) {
            {
                std::lock_guard<std::mutex> lk(g::devMutex);
                auto it = g::devices.find(u.Id().c_str());
                if (it == g::devices.end()) return;
                ApplyProps(it->second, u.Properties());
            }
            PostToUi(WM_RECOMPUTE);
        });
        g::watcher.Removed([](const DeviceWatcher&, const DeviceInformationUpdate& u) {
            {
                std::lock_guard<std::mutex> lk(g::devMutex);
                g::devices.erase(u.Id().c_str());
            }
            PostToUi(WM_RECOMPUTE);
        });
        g::watcher.EnumerationCompleted([](const DeviceWatcher&, const IInspectable&) {
            PostToUi(WM_RECOMPUTE);
        });
        g::watcher.Stopped([](const DeviceWatcher&, const IInspectable&) {
            PostToUi(WM_WATCHER_STOPPED);
        });
        g::watcher.Start();
    } catch (...) {
        g::watcher = nullptr;
        if (g::hWnd) SetTimer(g::hWnd, kWatcherRestartId, kWatcherRestartMs, nullptr);
    }
}

static void StopWatcher() {
    if (!g::watcher) return;
    try {
        auto st = g::watcher.Status();
        if (st == DeviceWatcherStatus::Started || st == DeviceWatcherStatus::EnumerationCompleted)
            g::watcher.Stop();
    } catch (...) {}
    g::watcher = nullptr;
}

static std::vector<BtDevice> SnapshotDevices() {
    std::lock_guard<std::mutex> lk(g::devMutex);
    std::vector<BtDevice> out;
    out.reserve(g::devices.size());
    for (const auto& kv : g::devices) out.push_back(kv.second);
    return out;
}

// One menu row per physical device: classic and LE endpoints of the same
// device share a container ID. The classic name wins.
static std::vector<MenuDevice> MergeDevices(const std::vector<BtDevice>& devs) {
    std::vector<MenuDevice> out;
    for (const auto& d : devs) {
        auto it = std::find_if(out.begin(), out.end(), [&](const MenuDevice& m) {
            return d.hasContainer && m.hasContainer && IsEqualGUID(m.container, d.container);
        });
        if (it == out.end()) {
            MenuDevice m;
            m.name         = d.name;
            m.container    = d.container;
            m.hasContainer = d.hasContainer;
            m.connected    = d.connected;
            out.push_back(std::move(m));
        } else {
            it->connected = it->connected || d.connected;
            if (!d.le && !d.name.empty()) it->name = d.name;
        }
    }
    std::sort(out.begin(), out.end(), [](const MenuDevice& a, const MenuDevice& b) {
        if (a.connected != b.connected) return a.connected;
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    return out;
}

// =============================================================================
// Bluetooth audio connect / disconnect
//
// Windows has no public "connect this paired device" call, but the Bluetooth
// audio driver accepts two one-shot KS properties (KSPROPSETID_BtAudio):
// reconnect and disconnect. They are reached through the audio endpoint's
// device topology: endpoint -> connector -> the KS filter part -> IKsControl.
// The endpoint's container ID ties it back to the paired device.
// =============================================================================

struct AudioFilter {
    GUID                     container{};
    std::wstring             filterId;   // device id of the KS filter (for de-duplication)
    std::wstring             endpointName;
    winrt::com_ptr<IKsControl> ks;
};

// Caller must have initialised COM on this thread.
static std::vector<AudioFilter> EnumBtAudioFilters(bool wantKs) {
    std::vector<AudioFilter> out;
    winrt::com_ptr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), en.put_void())))
        return out;

    winrt::com_ptr<IMMDeviceCollection> coll;
    if (FAILED(en->EnumAudioEndpoints(eAll, DEVICE_STATE_ACTIVE | DEVICE_STATE_UNPLUGGED,
                                      coll.put())))
        return out;

    UINT count = 0;
    coll->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        winrt::com_ptr<IMMDevice> dev;
        if (FAILED(coll->Item(i, dev.put()))) continue;

        AudioFilter f;
        {
            winrt::com_ptr<IPropertyStore> ps;
            if (FAILED(dev->OpenPropertyStore(STGM_READ, ps.put()))) continue;
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (FAILED(ps->GetValue(kPkeyContainerId, &pv)) || pv.vt != VT_CLSID || !pv.puuid) {
                PropVariantClear(&pv);
                continue;
            }
            f.container = *pv.puuid;
            PropVariantClear(&pv);
            if (SUCCEEDED(ps->GetValue(kPkeyFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal)
                f.endpointName = pv.pwszVal;
            PropVariantClear(&pv);
        }

        winrt::com_ptr<IDeviceTopology> topo;
        if (FAILED(dev->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr, topo.put_void())))
            continue;
        winrt::com_ptr<IConnector> conn, other;
        if (FAILED(topo->GetConnector(0, conn.put()))) continue;
        if (FAILED(conn->GetConnectedTo(other.put()))) continue;
        auto part = other.try_as<IPart>();
        if (!part) continue;

        winrt::com_ptr<IDeviceTopology> filterTopo;
        if (FAILED(part->GetTopologyObject(filterTopo.put()))) continue;
        LPWSTR fid = nullptr;
        if (FAILED(filterTopo->GetDeviceId(&fid)) || !fid) continue;
        f.filterId = fid;
        CoTaskMemFree(fid);

        // Only Bluetooth audio filters understand KSPROPSETID_BtAudio.
        std::wstring lower = f.filterId;
        for (auto& c : lower) c = static_cast<wchar_t>(std::towlower(c));
        if (lower.find(L"bth") == std::wstring::npos) continue;

        bool dup = std::any_of(out.begin(), out.end(),
                               [&](const AudioFilter& a) { return a.filterId == f.filterId; });
        if (dup) continue;

        if (wantKs) {
            // The filter's device id also names an IMMDevice, and that one hands
            // out IKsControl (IPart::Activate does not, for these filters).
            winrt::com_ptr<IMMDevice> filterDev;
            if (FAILED(en->GetDevice(f.filterId.c_str(), filterDev.put())) ||
                FAILED(filterDev->Activate(__uuidof(IKsControl), CLSCTX_ALL, nullptr,
                                           f.ks.put_void())))
                continue;
        }
        out.push_back(std::move(f));
    }
    return out;
}

static void RunAudioActionAsync(const MenuDevice& d, BtAction action) {
    GUID container = d.container;
    std::wstring name = d.name;
    std::thread([container, name, action] {
        auto* r = new ActionResult{ name, action, 0, 0, S_OK };
        if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
            for (auto& f : EnumBtAudioFilters(true)) {
                if (!IsEqualGUID(f.container, container) || !f.ks) continue;
                ++r->filters;
                KSPROPERTY prop = {};
                prop.Set   = KSPROPSETID_BtAudio;
                prop.Id    = action == BtAction::Connect ? KSPROPERTY_ONESHOT_RECONNECT
                                                         : KSPROPERTY_ONESHOT_DISCONNECT;
                prop.Flags = KSPROPERTY_TYPE_GET;
                ULONG bytes = 0;
                HRESULT hr = f.ks->KsProperty(&prop, sizeof(prop), nullptr, 0, &bytes);
                if (SUCCEEDED(hr)) ++r->ok; else r->lastError = hr;
            }
            CoUninitialize();
        }
        if (!g::hWnd || !PostMessageW(g::hWnd, WM_ACTION_DONE, 0, reinterpret_cast<LPARAM>(r)))
            delete r;
    }).detach();
}

// =============================================================================
// Icons - built at run time from the Windows Bluetooth icon in bthprops.cpl
// =============================================================================

enum class IconKind { On, Connected, Off };

// Collects the icon-group resource names of a module, in the same order the
// shell uses for "file.dll,index" icon locations.
static BOOL CALLBACK CollectIconGroup(HMODULE, LPCWSTR, LPWSTR name, LONG_PTR param) {
    auto* names = reinterpret_cast<std::vector<std::wstring>*>(param);
    if (IS_INTRESOURCE(name))
        names->push_back(L"#" + std::to_wstring(reinterpret_cast<ULONG_PTR>(name)));
    else
        names->push_back(name);
    return TRUE;
}

static HICON LoadIconFromFile(const wchar_t* file, int index, int size) {
    wchar_t sys[MAX_PATH] = {};
    GetSystemDirectoryW(sys, MAX_PATH);
    const std::wstring path = std::wstring(sys) + L"\\" + file;
    HMODULE mod = LoadLibraryExW(path.c_str(), nullptr,
                                 LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
    if (!mod) return nullptr;
    std::vector<std::wstring> names;
    EnumResourceNamesW(mod, RT_GROUP_ICON, CollectIconGroup, reinterpret_cast<LONG_PTR>(&names));
    HICON icon = nullptr;
    if (index >= 0 && static_cast<size_t>(index) < names.size()) {
        // "#20" style names are accepted by LoadImage as integer resource IDs.
        icon = static_cast<HICON>(LoadImageW(mod, names[index].c_str(), IMAGE_ICON,
                                             size, size, LR_DEFAULTCOLOR));
    }
    FreeLibrary(mod);
    return icon;
}

// The Bluetooth glyph Windows itself uses (Control Panel / legacy tray icon).
static HICON LoadBaseIcon(int size) {
    if (HICON h = LoadIconFromFile(L"bthprops.cpl", 2, size)) return h;
    return LoadIconFromFile(L"fsquirt.exe", 0, size);
}

// Renders an icon into straight-alpha 0xAARRGGBB pixels. Drawing once on black
// and once on white recovers the alpha channel whatever format the icon is in.
static bool RenderIcon(HICON icon, int size, std::vector<uint32_t>& out) {
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = size;
    bi.bmiHeader.biHeight      = -size;   // top-down
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    HDC screen = GetDC(nullptr);
    HDC mem    = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    if (!mem) return false;

    std::vector<uint32_t> onBlack, onWhite;
    bool ok = true;
    for (int pass = 0; pass < 2 && ok; ++pass) {
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp || !bits) { ok = false; break; }
        HGDIOBJ old = SelectObject(mem, bmp);
        auto* p = static_cast<uint32_t*>(bits);
        std::fill(p, p + size * size, pass == 0 ? 0x00000000u : 0x00FFFFFFu);
        DrawIconEx(mem, 0, 0, icon, size, size, 0, nullptr, DI_NORMAL);
        GdiFlush();
        (pass == 0 ? onBlack : onWhite).assign(p, p + size * size);
        SelectObject(mem, old);
        DeleteObject(bmp);
    }
    DeleteDC(mem);
    if (!ok) return false;

    out.resize(static_cast<size_t>(size) * size);
    for (size_t i = 0; i < out.size(); ++i) {
        const uint32_t b = onBlack[i], w = onWhite[i];
        int a = 0;
        for (int sh = 0; sh <= 16; sh += 8) {
            int ch = 255 - (static_cast<int>((w >> sh) & 0xFF) - static_cast<int>((b >> sh) & 0xFF));
            a = std::max(a, ch);
        }
        a = std::clamp(a, 0, 255);
        uint32_t px = 0;
        if (a > 0) {
            uint32_t rgb = 0;
            for (int sh = 0; sh <= 16; sh += 8) {
                int c = static_cast<int>((b >> sh) & 0xFF) * 255 / a;
                rgb |= static_cast<uint32_t>(std::min(c, 255)) << sh;
            }
            px = (static_cast<uint32_t>(a) << 24) | rgb;
        }
        out[i] = px;
    }
    return true;
}

// Straight-alpha "source over destination" for one pixel.
static uint32_t BlendOver(uint32_t dst, uint32_t srcRgb, double srcA) {
    const double da = ((dst >> 24) & 0xFF) / 255.0;
    const double oa = srcA + da * (1.0 - srcA);
    if (oa <= 0.0) return 0;
    uint32_t res = static_cast<uint32_t>(std::lround(oa * 255.0)) << 24;
    for (int sh = 0; sh <= 16; sh += 8) {
        const double sc = (srcRgb >> sh) & 0xFF;
        const double dc = (dst >> sh) & 0xFF;
        const double c  = (sc * srcA + dc * da * (1.0 - srcA)) / oa;
        res |= static_cast<uint32_t>(std::clamp<long>(std::lround(c), 0, 255)) << sh;
    }
    return res;
}

static void FillCircle(std::vector<uint32_t>& px, int size, double cx, double cy,
                       double r, uint32_t rgb) {
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const double d   = std::hypot(x + 0.5 - cx, y + 0.5 - cy);
            const double cov = std::clamp(r - d + 0.5, 0.0, 1.0);   // anti-aliased edge
            if (cov > 0.0) {
                auto& p = px[static_cast<size_t>(y) * size + x];
                p = BlendOver(p, rgb, cov);
            }
        }
    }
}

static HICON PixelsToIcon(const std::vector<uint32_t>& px, int size) {
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = size;
    bi.bmiHeader.biHeight      = -size;
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP color = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!color || !bits) { if (color) DeleteObject(color); return nullptr; }
    memcpy(bits, px.data(), px.size() * sizeof(uint32_t));

    // All-zero AND mask: the alpha channel of the colour bitmap does the work.
    std::vector<BYTE> maskBits(static_cast<size_t>((size + 15) / 16 * 2) * size, 0);
    HBITMAP mask = CreateBitmap(size, size, 1, 1, maskBits.data());

    ICONINFO ii = {};
    ii.fIcon    = TRUE;
    ii.hbmMask  = mask;
    ii.hbmColor = color;
    HICON icon = mask ? CreateIconIndirect(&ii) : nullptr;
    if (mask) DeleteObject(mask);
    DeleteObject(color);
    return icon;
}

static HICON BuildIcon(IconKind kind, int size = 0) {
    if (size <= 0) size = GetSystemMetrics(SM_CXSMICON);
    HICON base = LoadBaseIcon(size);
    if (!base) return nullptr;
    std::vector<uint32_t> px;
    const bool ok = RenderIcon(base, size, px);
    DestroyIcon(base);
    if (!ok) return nullptr;

    if (kind == IconKind::Off) {
        // Grey and faded, like a disabled control.
        for (auto& p : px) {
            const uint32_t a = (p >> 24) & 0xFF;
            const double lum = 0.30 * ((p >> 16) & 0xFF) + 0.59 * ((p >> 8) & 0xFF) + 0.11 * (p & 0xFF);
            const uint32_t gr = static_cast<uint32_t>(std::clamp(lum * 0.6 + 70.0, 0.0, 255.0));
            p = (static_cast<uint32_t>(a * 0.6) << 24) | (gr << 16) | (gr << 8) | gr;
        }
    } else if (kind == IconKind::Connected) {
        // Small green dot in the bottom-right corner, with a white rim.
        const double r  = size * 0.20;
        const double rim = std::max(1.0, size / 16.0);
        const double c  = size - r - rim;
        FillCircle(px, size, c, c, r + rim, 0xFFFFFF);
        FillCircle(px, size, c, c, r, 0x16A34A);
    }
    return PixelsToIcon(px, size);
}

// =============================================================================
// Tray icon
// =============================================================================

static void FillNotifyIconData(NOTIFYICONDATAW& nid) {
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = g::hWnd;
    nid.uID              = kTrayIconId;
    nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = WM_TRAY_CALLBACK;
}

static IconKind IconForState(const TrayState& s) {
    switch (s.radio) {
        case RadioUi::Off:
        case RadioUi::Disabled:
        case RadioUi::None:
            return IconKind::Off;
        default:
            return s.connectedNames.empty() ? IconKind::On : IconKind::Connected;
    }
}

static std::wstring TooltipForState(const TrayState& s) {
    switch (s.radio) {
        case RadioUi::None:     return L"Bluetooth: no adapter found";
        case RadioUi::Off:      return L"Bluetooth: off";
        case RadioUi::Disabled: return L"Bluetooth: off (airplane mode)";
        default: break;
    }
    if (!g::pendingName.empty()) {
        return (g::pendingAction == BtAction::Connect ? L"Connecting to " : L"Disconnecting ")
               + g::pendingName + L"...";
    }
    if (s.connectedNames.empty()) return L"Bluetooth: on, nothing connected";
    std::wstring t = L"Bluetooth: ";
    for (size_t i = 0; i < s.connectedNames.size(); ++i) {
        if (i) t += L", ";
        t += s.connectedNames[i];
    }
    return t;
}

static void SetTrayIcon(DWORD message) {
    HICON icon = BuildIcon(IconForState(g::currentState));
    if (!icon) icon = LoadIconW(nullptr, IDI_APPLICATION);

    NOTIFYICONDATAW nid;
    FillNotifyIconData(nid);
    nid.hIcon = icon;
    wcsncpy_s(nid.szTip, TooltipForState(g::currentState).c_str(), _TRUNCATE);
    Shell_NotifyIconW(message, &nid);

    if (message == NIM_ADD) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
    }
    if (g::currentIcon) DestroyIcon(g::currentIcon);
    g::currentIcon = icon;
}

static void AddTrayIcon()    { SetTrayIcon(NIM_ADD); }
static void UpdateTrayIcon() { SetTrayIcon(NIM_MODIFY); }

static void RemoveTrayIcon() {
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd   = g::hWnd;
    nid.uID    = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

static TrayState ComputeState() {
    TrayState s;
    s.radio = CurrentRadio();
    for (const auto& d : MergeDevices(SnapshotDevices())) {
        if (d.connected) s.connectedNames.push_back(d.name);
    }
    return s;
}

static void Recompute(bool force = false) {
    TrayState s = ComputeState();
    if (force || !g::stateValid || s != g::currentState) {
        g::currentState = std::move(s);
        g::stateValid   = true;
        UpdateTrayIcon();
    }
}

// =============================================================================
// Menus
// =============================================================================

constexpr UINT IDM_DEVICE_BASE = 5000;   // + index into g_menuDevices
constexpr size_t kMaxDevices   = 40;

static POINT                   g_lastClick = {};
static std::vector<MenuDevice> g_menuDevices;   // what the open menu was built from

static int Msg(const std::wstring& text, UINT type = MB_OK | MB_ICONWARNING) {
    return MessageBoxW(nullptr, text.c_str(), L"Bluetooth", type | MB_SETFOREGROUND | MB_TOPMOST);
}

static void Open(const wchar_t* target, const wchar_t* fallback = nullptr) {
    auto rc = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", target, nullptr, nullptr, SW_SHOW));
    if (rc <= 32 && fallback) ShellExecuteW(nullptr, L"open", fallback, nullptr, nullptr, SW_SHOW);
}

static void OpenBluetoothSettings() { Open(L"ms-settings:bluetooth"); }

static void AddDevice() {
    Open(L"ms-settings-connectabledevices:devicediscovery", L"ms-settings:bluetooth");
}

static void SendReceiveFiles() {
    wchar_t sys[MAX_PATH] = {};
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring exe = std::wstring(sys) + L"\\fsquirt.exe";
    Open(exe.c_str());
}

static std::wstring MenuEscape(const std::wstring& s) {
    std::wstring out;
    for (wchar_t c : s) {
        if (c == L'&') out += L"&&";
        else if (c == L'\t') out += L' ';
        else out += c;
    }
    return out;
}

static void TrackMenu(HMENU menu, POINT pt) {
    // Open upwards when the bar is at the bottom of the screen, downwards at the top.
    UINT align = TPM_BOTTOMALIGN;
    MONITORINFO mi = { sizeof(mi) };
    if (GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi) &&
        pt.y < (mi.rcMonitor.top + mi.rcMonitor.bottom) / 2) {
        align = TPM_TOPALIGN;
    }
    SetForegroundWindow(g::hWnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | align, pt.x, pt.y, 0, g::hWnd, nullptr);
    PostMessageW(g::hWnd, WM_NULL, 0, 0);
}

static void ShowDeviceMenu(POINT pt) {
    const RadioUi radio = CurrentRadio();
    RefreshRadioAsync();   // pick up adapters that came or went since last time

    g_menuDevices = MergeDevices(SnapshotDevices());
    if (g_menuDevices.size() > kMaxDevices) g_menuDevices.resize(kMaxDevices);

    // Which devices have Bluetooth audio endpoints (and so can be connected
    // from here). STA is fine for this; the KS calls themselves run elsewhere.
    for (const auto& f : EnumBtAudioFilters(false)) {
        for (auto& d : g_menuDevices) {
            if (d.hasContainer && IsEqualGUID(d.container, f.container)) d.audio = true;
        }
    }

    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    if (radio == RadioUi::None) {
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"No Bluetooth adapter found");
    } else if (radio == RadioUi::Disabled) {
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"Bluetooth is off (airplane mode / hardware switch)");
        AppendMenuW(menu, MF_STRING, IDM_AIRPLANE, L"Airplane mode settings...");
    } else if (radio == RadioUi::Off) {
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"Bluetooth is off");
        AppendMenuW(menu, MF_STRING, IDM_RADIO, L"Turn Bluetooth &on");
    } else {
        if (!g::pendingName.empty()) {
            std::wstring t = (g::pendingAction == BtAction::Connect ? L"Connecting to " : L"Disconnecting ")
                             + MenuEscape(g::pendingName) + L"...";
            AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, t.c_str());
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }
        if (g_menuDevices.empty()) {
            AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"No paired devices");
        }
        for (size_t i = 0; i < g_menuDevices.size(); ++i) {
            const MenuDevice& d = g_menuDevices[i];
            std::wstring label = MenuEscape(d.name.empty() ? L"(unnamed device)" : d.name);
            if (d.audio)
                label += d.connected ? L"\tDisconnect" : L"\tConnect";
            else
                label += d.connected ? L"\tConnected" : L"\tPaired";
            UINT flags = MF_STRING | (d.connected ? MF_CHECKED : 0);
            AppendMenuW(menu, flags, IDM_DEVICE_BASE + static_cast<UINT>(i), label.c_str());
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDM_ADD_DEVICE, L"&Add a device...");
        AppendMenuW(menu, MF_STRING, IDM_SEND_FILES, L"Send or receive &files...");
        AppendMenuW(menu, MF_STRING | ((g::radioBusy || radio != RadioUi::On) ? MF_GRAYED : 0), IDM_RADIO,
                    L"Turn Bluetooth o&ff");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_OPEN_SETTINGS, L"Bluetooth &settings");

    TrackMenu(menu, pt);
    DestroyMenu(menu);
}

static void ShowContextMenu(POINT pt) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, IDM_DEVICE_LIST, L"Bluetooth &devices...");
    SetMenuDefaultItem(menu, IDM_DEVICE_LIST, FALSE);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_OPEN_SETTINGS,  L"Bluetooth &settings");
    AppendMenuW(menu, MF_STRING, IDM_OPEN_PRINTERS,  L"Devices and &Printers");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_REFRESH,        L"&Refresh");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT,           L"E&xit");
    TrackMenu(menu, pt);
    DestroyMenu(menu);
}

static void OnDeviceClicked(const MenuDevice& d) {
    if (!d.audio || !d.hasContainer) {
        // Keyboards, mice, phones...: Windows connects these by itself.
        OpenBluetoothSettings();
        return;
    }
    if (!g::pendingName.empty()) return;   // one at a time
    g::pendingName   = d.name;
    g::pendingAction = d.connected ? BtAction::Disconnect : BtAction::Connect;
    Recompute(true);   // tooltip shows progress
    RunAudioActionAsync(d, g::pendingAction);
}

static void OnActionDone(const ActionResult& r) {
    g::pendingName.clear();
    Recompute(true);
    if (r.ok > 0) return;   // the watcher reports the new connection state
    wchar_t buf[512];
    if (r.filters == 0) {
        swprintf_s(buf, L"%s has no Bluetooth audio connection that can be %s from here.\n\n"
                        L"Open Bluetooth settings?",
                   r.name.c_str(), r.action == BtAction::Connect ? L"connected" : L"disconnected");
    } else {
        swprintf_s(buf, L"Windows refused to %s %s (error 0x%08lX).\n\n"
                        L"Make sure the device is switched on and in range.\n\n"
                        L"Open Bluetooth settings?",
                   r.action == BtAction::Connect ? L"connect" : L"disconnect", r.name.c_str(),
                   static_cast<unsigned long>(r.lastError));
    }
    if (Msg(buf, MB_YESNO | MB_ICONWARNING) == IDYES) OpenBluetoothSettings();
}

// =============================================================================
// Window procedure
// =============================================================================

static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == g::taskbarCreatedMsg && g::taskbarCreatedMsg != 0) {
        // Explorer / the replacement taskbar restarted; re-add our icon.
        AddTrayIcon();
        return 0;
    }

    switch (msg) {
    case WM_RECOMPUTE:
        Recompute();
        return 0;

    case WM_ACTION_DONE: {
        auto* r = reinterpret_cast<ActionResult*>(lParam);
        if (r) { OnActionDone(*r); delete r; }
        return 0;
    }

    case WM_RADIO_FAILED:
        if (Msg(L"Windows would not change the Bluetooth radio.\n\nOpen Bluetooth settings?",
                MB_YESNO | MB_ICONWARNING) == IDYES)
            OpenBluetoothSettings();
        return 0;

    case WM_WATCHER_STOPPED:
        // Aborted (e.g. Bluetooth service restarted): start again shortly.
        if (!g::exiting) {
            StopWatcher();
            SetTimer(hWnd, kWatcherRestartId, kWatcherRestartMs, nullptr);
        }
        return 0;

    case WM_TIMER:
        KillTimer(hWnd, wParam);
        if (wParam == kDevChangeTimerId) {
            RefreshRadioAsync();
        } else if (wParam == kWatcherRestartId && !g::exiting) {
            {
                std::lock_guard<std::mutex> lk(g::devMutex);
                g::devices.clear();
            }
            StartWatcher();
            Recompute();
        }
        return 0;

    case WM_DEVICECHANGE:
        // Adapters enabled / disabled / plugged in: look for the radio again.
        if (wParam == DBT_DEVNODES_CHANGED)
            SetTimer(hWnd, kDevChangeTimerId, kDevChangeDelayMs, nullptr);
        return TRUE;

    case WM_POWERBROADCAST:
        if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND)
            RefreshRadioAsync();
        return TRUE;

    case WM_DPICHANGED:
    case WM_DISPLAYCHANGE:
        Recompute(true);   // rebuild the icon at the new size
        return 0;

    case WM_TRAY_CALLBACK: {
        // NOTIFYICON_VERSION_4 packs the event in LOWORD(lParam) and the screen
        // position of the click in wParam.
        UINT event = LOWORD(lParam);
        POINT pt = { GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam) };
        switch (event) {
        case NIN_SELECT:
        case NIN_KEYSELECT:
        case WM_LBUTTONUP:
            if (pt.x == 0 && pt.y == 0) GetCursorPos(&pt);
            g_lastClick = pt;
            ShowDeviceMenu(pt);
            break;
        case WM_CONTEXTMENU:
        case WM_RBUTTONUP:
            if (pt.x == 0 && pt.y == 0) GetCursorPos(&pt);
            g_lastClick = pt;
            ShowContextMenu(pt);
            break;
        default:
            break;
        }
        return 0;
    }

    case WM_COMMAND: {
        const UINT id = LOWORD(wParam);
        if (id >= IDM_DEVICE_BASE && id < IDM_DEVICE_BASE + g_menuDevices.size()) {
            OnDeviceClicked(g_menuDevices[id - IDM_DEVICE_BASE]);
            return 0;
        }
        switch (id) {
        case IDM_DEVICE_LIST:   ShowDeviceMenu(g_lastClick); break;
        case IDM_RADIO:         SetRadioAsync(CurrentRadio() != RadioUi::On); break;
        case IDM_ADD_DEVICE:    AddDevice(); break;
        case IDM_SEND_FILES:    SendReceiveFiles(); break;
        case IDM_AIRPLANE:      Open(L"ms-settings:network-airplanemode"); break;
        case IDM_OPEN_SETTINGS: OpenBluetoothSettings(); break;
        case IDM_OPEN_PRINTERS: Open(L"shell:::{A8A91A66-3A7D-4424-8D24-04E180695C7A}"); break;
        case IDM_REFRESH:
            RefreshRadioAsync();
            Recompute(true);
            break;
        case IDM_EXIT:
            g::exiting = true;
            RemoveTrayIcon();
            DestroyWindow(g::hWnd);
            break;
        }
        return 0;
    }

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

// =============================================================================
// Diagnostics: BluetoothTrayIcon.exe --dump <file>
// Writes what the app can see, to check device / audio-endpoint matching.
// =============================================================================

static int RunDump(const wchar_t* path) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"w, ccs=UTF-8") != 0 || !f) return 2;
    try {
        for (const auto& r : Radio::GetRadiosAsync().get()) {
            fwprintf(f, L"radio: %s kind=%d state=%d\n", r.Name().c_str(),
                     static_cast<int>(r.Kind()), static_cast<int>(r.State()));
        }
        std::wstring aqs = L"(";
        aqs += BluetoothDevice::GetDeviceSelectorFromPairingState(true).c_str();
        aqs += L") OR (";
        aqs += BluetoothLEDevice::GetDeviceSelectorFromPairingState(true).c_str();
        aqs += L")";
        auto props = winrt::single_threaded_vector<hstring>({ kPropConnected, kPropContainer });
        for (const auto& di : DeviceInformation::FindAllAsync(aqs, props,
                 DeviceInformationKind::AssociationEndpoint).get()) {
            BtDevice d;
            d.id = di.Id().c_str();
            ApplyProps(d, di.Properties());
            fwprintf(f, L"device: %s | connected=%d | container=%s | %s\n", di.Name().c_str(),
                     d.connected ? 1 : 0, d.hasContainer ? GuidToString(d.container).c_str() : L"-",
                     d.id.c_str());
        }
    } catch (const winrt::hresult_error& e) {
        fwprintf(f, L"winrt error 0x%08X %s\n", static_cast<unsigned>(e.code()), e.message().c_str());
    }
    {
        winrt::com_ptr<IMMDeviceEnumerator> en;
        winrt::com_ptr<IMMDeviceCollection> coll;
        UINT n = 0;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                __uuidof(IMMDeviceEnumerator), en.put_void())) &&
            SUCCEEDED(en->EnumAudioEndpoints(eAll, DEVICE_STATEMASK_ALL, coll.put())))
            coll->GetCount(&n);
        for (UINT i = 0; i < n; ++i) {
            winrt::com_ptr<IMMDevice> dev;
            coll->Item(i, dev.put());
            DWORD state = 0;
            dev->GetState(&state);
            std::wstring name, cont = L"-";
            winrt::com_ptr<IPropertyStore> ps;
            if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, ps.put()))) {
                PROPVARIANT pv; PropVariantInit(&pv);
                if (SUCCEEDED(ps->GetValue(kPkeyFriendlyName, &pv)) && pv.vt == VT_LPWSTR) name = pv.pwszVal;
                PropVariantClear(&pv);
                if (SUCCEEDED(ps->GetValue(kPkeyContainerId, &pv))) {
                    cont = L"vt=" + std::to_wstring(pv.vt);
                    if (pv.vt == VT_CLSID && pv.puuid) cont = GuidToString(*pv.puuid);
                }
                PropVariantClear(&pv);
            }
            std::wstring filter = L"-";
            winrt::com_ptr<IDeviceTopology> topo;
            winrt::com_ptr<IConnector> conn, other;
            HRESULT hr = dev->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr, topo.put_void());
            if (SUCCEEDED(hr)) hr = topo->GetConnector(0, conn.put());
            if (SUCCEEDED(hr)) hr = conn->GetConnectedTo(other.put());
            if (SUCCEEDED(hr)) {
                if (auto part = other.try_as<IPart>()) {
                    winrt::com_ptr<IDeviceTopology> ft;
                    LPWSTR fid = nullptr;
                    if (SUCCEEDED(part->GetTopologyObject(ft.put())) && SUCCEEDED(ft->GetDeviceId(&fid)) && fid) {
                        filter = fid;
                        CoTaskMemFree(fid);
                    }
                }
            } else {
                wchar_t b[32]; swprintf_s(b, L"hr=0x%08lX", static_cast<unsigned long>(hr)); filter = b;
            }
            fwprintf(f, L"endpoint: %s | state=%lu | container=%s | filter=%s\n",
                     name.c_str(), state, cont.c_str(), filter.c_str());
        }
    }
    for (const auto& a : EnumBtAudioFilters(true)) {
        fwprintf(f, L"audio: %s | container=%s | ks=%d | %s\n", a.endpointName.c_str(),
                 GuidToString(a.container).c_str(), a.ks ? 1 : 0, a.filterId.c_str());
    }
    fclose(f);
    return 0;
}

// =============================================================================
// Entry point
// =============================================================================

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, LPWSTR, int) {
    g::hInstance = hInstance;

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc >= 3 && _wcsicmp(argv[1], L"--icons") == 0) {
        // Writes the three icon states side by side to a .bmp, for checking the artwork.
        const int size = argc >= 4 ? _wtoi(argv[3]) : 32;
        const IconKind kinds[] = { IconKind::On, IconKind::Connected, IconKind::Off };
        const int w = size * 3 + 8, h = size + 4;
        std::vector<uint32_t> sheet(static_cast<size_t>(w) * h, 0xFFD4D0C8);   // classic grey
        for (int k = 0; k < 3; ++k) {
            HICON ic = BuildIcon(kinds[k], size);
            std::vector<uint32_t> out;
            const bool ok = ic && RenderIcon(ic, size, out);
            if (ic) DestroyIcon(ic);
            if (!ok) return 3;
            for (int y = 0; y < size; ++y)
                for (int x = 0; x < size; ++x) {
                    auto& d = sheet[static_cast<size_t>(y + 2) * w + 2 + k * (size + 2) + x];
                    const uint32_t s = out[static_cast<size_t>(y) * size + x];
                    d = BlendOver(d, s & 0xFFFFFF, ((s >> 24) & 0xFF) / 255.0) | 0xFF000000;
                }
        }
        FILE* f = nullptr;
        if (_wfopen_s(&f, argv[2], L"wb") != 0 || !f) return 2;
        BITMAPFILEHEADER fh = {};
        BITMAPINFOHEADER ih = {};
        ih.biSize = sizeof(ih); ih.biWidth = w; ih.biHeight = -h; ih.biPlanes = 1; ih.biBitCount = 32;
        fh.bfType = 0x4D42; fh.bfOffBits = sizeof(fh) + sizeof(ih);
        fh.bfSize = fh.bfOffBits + static_cast<DWORD>(sheet.size() * 4);
        fwrite(&fh, sizeof(fh), 1, f); fwrite(&ih, sizeof(ih), 1, f);
        fwrite(sheet.data(), 4, sheet.size(), f);
        fclose(f);
        LocalFree(argv);
        return 0;
    }
    if (argv && argc >= 3 && _wcsicmp(argv[1], L"--dump") == 0) {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        int rc = RunDump(argv[2]);
        LocalFree(argv);
        return rc;
    }
    if (argv) LocalFree(argv);

    // Single-instance guard.
    HANDLE mutex = CreateMutexW(nullptr, FALSE, kAppMutexName);
    if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    // STA for the window and the menus; blocking WinRT / KS work goes to MTA threads.
    winrt::init_apartment(winrt::apartment_type::single_threaded);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    g::taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInstance;
    wc.lpszClassName = kWindowClassName;
    if (!RegisterClassExW(&wc)) {
        CloseHandle(mutex);
        return 1;
    }

    // Hidden top-level window (not message-only: it needs WM_DEVICECHANGE broadcasts).
    g::hWnd = CreateWindowExW(0, kWindowClassName, L"", 0,
        0, 0, 0, 0, nullptr, nullptr, hInstance, nullptr);
    if (!g::hWnd) {
        CloseHandle(mutex);
        return 1;
    }
    RegisterSuspendResumeNotification(g::hWnd, DEVICE_NOTIFY_WINDOW_HANDLE);

    g::currentState = ComputeState();
    g::stateValid   = true;
    AddTrayIcon();

    RefreshRadioAsync();
    StartWatcher();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g::exiting = true;
    g::hWnd    = nullptr;
    StopWatcher();
    {
        std::lock_guard<std::mutex> lk(g::radioMutex);
        if (g::radio) {
            try { g::radio.StateChanged(g::radioToken); } catch (...) {}
            g::radio = nullptr;
        }
    }
    if (g::currentIcon) DestroyIcon(g::currentIcon);
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    // Worker threads may still be finishing a WinRT call; skip static destructors.
    ExitProcess(static_cast<UINT>(msg.wParam));
}
