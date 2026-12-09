#include "neurodragon/utils/Gpu.h"

#include "neurodragon/utils/Utils.h"

#include <Windows.h>

#include <algorithm>

namespace neurodragon::utils {
namespace {

// The display id is what tells NVIDIA apart from Intel/AMD and from the virtual
// adapters (IddCx) some remote-desktop tools install.
bool isNvidia(::DISPLAY_DEVICEW const& device) {
    std::wstring const id(device.DeviceID);
    if (id.find(L"VEN_10DE") != std::wstring::npos) {
        return true;
    }
    std::wstring const name(device.DeviceString);
    return name.find(L"NVIDIA") != std::wstring::npos;
}

} // namespace

std::vector<GpuAdapter> nvidiaAdapters() {
    std::vector<GpuAdapter> out;

    for (DWORD index = 0;; ++index) {
        ::DISPLAY_DEVICEW device{};
        device.cb = sizeof(device);
        if (::EnumDisplayDevicesW(nullptr, index, &device, 0) == 0) {
            break;
        }
        if (!isNvidia(device)) {
            continue;
        }
        std::string const description = toUtf8(device.DeviceString);
        std::string const deviceId    = toUtf8(device.DeviceID);
        // One entry per adapter, not per monitor/output: the same card is listed once
        // per attached display.
        auto const seen = std::find_if(out.begin(), out.end(), [&](GpuAdapter const& existing) {
            return existing.deviceId == deviceId && existing.description == description;
        });
        if (seen != out.end()) {
            continue;
        }
        GpuAdapter adapter;
        adapter.description = description;
        adapter.series      = seriesFromDescription(description);
        adapter.deviceId    = deviceId;
        out.push_back(std::move(adapter));
    }

    std::stable_sort(out.begin(), out.end(), [](GpuAdapter const& a, GpuAdapter const& b) {
        return a.series > b.series;
    });
    return out;
}

} // namespace neurodragon::utils
