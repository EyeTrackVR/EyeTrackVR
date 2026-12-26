// Names by DirectShow, in the order OpenCV counts cameras, and stable device ids by WMI
#include "platform/win_util.hpp"

#define NO_DSHOW_STRSAFE  // its header marks standard C functions as deprecated
#include <dshow.h>
#include <wbemidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "camera/camera_enum.hpp"
#include "core/clock.hpp"
#include "core/log.hpp"

namespace etvr {

std::vector<UvcCamera> windows_uvc_cameras();

namespace {

using Microsoft::WRL::ComPtr;

const log::Logger logger("camera_enum");
constexpr double kPnpTimeoutS = 8.0;

// The classes by value: strmiids.lib repeats ids that a static OpenCV brings too
constexpr GUID kDeviceEnumerator = {0x62BE5D10, 0x60EB, 0x11D0, {0xBD, 0x3B, 0x00, 0xA0, 0xC9, 0x11, 0xCE, 0x86}};
constexpr GUID kVideoInputs = {0x860BB310, 0x5D01, 0x11D0, {0xBD, 0x3B, 0x00, 0xA0, 0xC9, 0x11, 0xCE, 0x86}};
constexpr GUID kWbemLocator = {0x4590F811, 0x1D3A, 0x11D0, {0x89, 0x1F, 0x00, 0xAA, 0x00, 0x4B, 0x2E, 0x24}};

// COM for this scope, whatever apartment the thread is in already
class ComScope {
public:
    ComScope() : started_(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {}
    ~ComScope() {
        if (started_) CoUninitialize();
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;

private:
    const bool started_;
};

class Text {
public:
    explicit Text(const wchar_t* text) : value(SysAllocString(text)) {}
    ~Text() { SysFreeString(value); }
    Text(const Text&) = delete;
    Text& operator=(const Text&) = delete;
    const BSTR value;
};

struct Variant : VARIANT {
    Variant() { VariantInit(this); }
    ~Variant() { VariantClear(this); }
    Variant(const Variant&) = delete;
    Variant& operator=(const Variant&) = delete;
    std::string text() const { return vt == VT_BSTR && bstrVal ? win::utf8({bstrVal, SysStringLen(bstrVal)}) : std::string(); }
};

// nullopt when DirectShow doesn't answer
std::optional<std::vector<std::string>> directshow_names() {
    ComPtr<ICreateDevEnum> devices;
    HRESULT result = CoCreateInstance(kDeviceEnumerator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(devices.GetAddressOf()));
    ComPtr<IEnumMoniker> monikers;
    if (SUCCEEDED(result)) result = devices->CreateClassEnumerator(kVideoInputs, monikers.GetAddressOf(), 0);
    if (FAILED(result)) {
        logger.debug("DirectShow camera enumeration failed: {:#010x}", static_cast<uint32_t>(result));
        return std::nullopt;
    }
    std::vector<std::string> names;
    if (result != S_OK) return names;  // S_FALSE: no camera
    ComPtr<IMoniker> moniker;
    while (monikers->Next(1, moniker.ReleaseAndGetAddressOf(), nullptr) == S_OK) {
        ComPtr<IPropertyBag> properties;
        Variant name;
        if (SUCCEEDED(moniker->BindToStorage(nullptr, nullptr, IID_PPV_ARGS(properties.GetAddressOf()))))
            properties->Read(L"FriendlyName", &name, nullptr);
        names.push_back(name.text());  // also without a name: OpenCV counts every device when it opens one
    }
    return names;
}

void let_impersonate(IUnknown* proxy) {
    CoSetProxyBlanket(proxy, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr,
                      EOAC_NONE);
}

// (friendly name, DeviceID) in PnP order
std::vector<std::pair<std::string, std::string>> pnp_cameras() {
    const auto failed = [](const char* what, HRESULT result) {
        logger.debug("Windows PnP enumeration failed: {} {:#010x}", what, static_cast<uint32_t>(result));
        return std::vector<std::pair<std::string, std::string>>();
    };
    ComPtr<IWbemLocator> locator;
    HRESULT result = CoCreateInstance(kWbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(locator.GetAddressOf()));
    if (FAILED(result)) return failed("no locator", result);
    ComPtr<IWbemServices> services;
    const Text place(L"ROOT\\CIMV2");
    result = locator->ConnectServer(place.value, nullptr, nullptr, nullptr, WBEM_FLAG_CONNECT_USE_MAX_WAIT, nullptr, nullptr,
                                    services.GetAddressOf());
    if (FAILED(result)) return failed("no connection", result);
    let_impersonate(services.Get());
    const Text language(L"WQL");
    const Text query(L"SELECT Name, DeviceID FROM Win32_PnPEntity WHERE PNPClass = 'Camera' OR PNPClass = 'Image' OR Service = 'usbvideo'");
    ComPtr<IEnumWbemClassObject> rows;
    result = services->ExecQuery(language.value, query.value, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr,
                                 rows.GetAddressOf());
    if (FAILED(result)) return failed("no query", result);
    let_impersonate(rows.Get());

    std::vector<std::pair<std::string, std::string>> cameras;
    const double deadline = now_s() + kPnpTimeoutS;
    while (true) {
        ComPtr<IWbemClassObject> row;
        ULONG count = 0;
        const double left_ms = std::max(0.0, deadline - now_s()) * 1000.0;
        result = rows->Next(static_cast<long>(left_ms), 1, row.GetAddressOf(), &count);
        if (result == WBEM_S_TIMEDOUT || FAILED(result)) return failed("no answer", result);
        if (!count) return cameras;
        Variant name, id;
        row->Get(L"Name", 0, &name, nullptr, nullptr);
        row->Get(L"DeviceID", 0, &id, nullptr, nullptr);
        std::string address = id.text();
        if (address.empty()) continue;
        std::string shown = name.text();
        cameras.emplace_back(shown.empty() ? "Camera" : std::move(shown), std::move(address));
    }
}

}  // namespace

std::vector<UvcCamera> windows_uvc_cameras() {
    const ComScope com;
    const auto names = directshow_names();
    if (names && names->empty()) return {};  // the ids cost far more than the names, and an unplugged camera is looked for all the time
    const auto pnp = pnp_cameras();
    if (names) return pair_windows_cameras(*names, pnp);
    std::vector<UvcCamera> cameras;
    for (const auto& [name, id] : pnp) cameras.push_back({static_cast<int>(cameras.size()), name, id});
    return cameras;
}

}  // namespace etvr
