#include "neurodragon/nr/D3D12Bridge.h"
#include "neurodragon/nr/NrLog.h"

#include <Windows.h>

#include <d3d12.h>

#include <cstdint>
#include <string>

// Both lines belong together: Macro.h lets the engine/i18n headers coexist with
// <d3d12.h>, and "key"_tr is the project's one i18n idiom (ADR 0004).
#include "neurodragon/Macro.h"

#include "ll/api/i18n/I18n.h"

using ll::i18n_literals::operator""_tr;

namespace neurodragon::nr {

// NGX result codes as user-visible text; the catalogue is in lang/<locale>.json.
std::string getReason(uint32_t exitCode) {
    switch (exitCode) {
    case 0x1u:
        return "nr.result.success"_tr();
    case 0xBAD00000u:
        return "nr.result.fail"_tr();
    case 0xBAD00001u:
        return "nr.result.featureNotSupported"_tr();
    case 0xBAD00002u:
        return "nr.result.platformError"_tr();
    case 0xBAD00003u:
        return "nr.result.featureAlreadyExists"_tr();
    case 0xBAD00004u:
        return "nr.result.featureNotFound"_tr();
    case 0xBAD00005u:
        return "nr.result.invalidParameter"_tr();
    case 0xBAD00006u:
        return "nr.result.scratchBufferTooSmall"_tr();
    case 0xBAD00007u:
        return "nr.result.notInitialized"_tr();
    case 0xBAD00008u:
        return "nr.result.unsupportedInputFormat"_tr();
    case 0xBAD00009u:
        return "nr.result.rwFlagMissing"_tr();
    case 0xBAD0000Au:
        return "nr.result.missingInput"_tr();
    case 0xBAD0000Bu:
        return "nr.result.unableToInitFeature"_tr();
    case 0xBAD0000Cu:
        return "nr.result.outOfDate"_tr();
    case 0xBAD0000Du:
        return "nr.result.outOfGpuMemory"_tr();
    case 0xBAD0000Eu:
        return "nr.result.unsupportedFormat"_tr();
    case 0xBAD0000Fu:
        return "nr.result.appDataPath"_tr();
    case 0xBAD00010u:
        return "nr.result.unsupportedParameter"_tr();
    case 0xBAD00011u:
        return "nr.result.denied"_tr();
    case 0xBAD00012u:
        return "nr.result.notImplemented"_tr();
    default:
        return "nr.result.unknown"_tr();
    }
}

namespace {

bool readable(void const* p, std::size_t bytes) {
    if (!p) {
        return false;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) {
        return false;
    }
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) {
        return false;
    }
    auto const start = reinterpret_cast<std::uintptr_t>(p);
    auto const begin = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
    return start + bytes <= begin + mbi.RegionSize;
}

bool inImage(void const* p) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) {
        return false;
    }
    return mbi.Type == MEM_IMAGE;
}


} // namespace

ResourceInfo describe(void* resource) {
    ResourceInfo info{};
    if (!resource || !readable(resource, sizeof(void*))) {
        return info;
    }
    // A real COM object starts with a vtable pointer into a loaded image. This
    // rejects stack addresses, string pointers and stale heap blocks before we
    // ever issue a virtual call, so a wrong guess prints "unreadable" instead of
    // faulting the client.
    auto** vtable = *reinterpret_cast<void***>(resource);
    if (!vtable || !inImage(vtable) || !readable(vtable, 3 * sizeof(void*))) {
        return info;
    }

    auto*                     res  = static_cast<ID3D12Resource*>(resource);
    D3D12_RESOURCE_DESC const desc = res->GetDesc();
    info.dimension                 = static_cast<std::uint32_t>(desc.Dimension);
    info.format                    = static_cast<std::uint32_t>(desc.Format);
    info.width                     = desc.Width;
    info.height                    = desc.Height;
    info.depthOrArray              = desc.DepthOrArraySize;
    info.mips                      = desc.MipLevels;
    info.sampleCount               = desc.SampleDesc.Count;
    info.sampleQuality             = desc.SampleDesc.Quality;
    info.flags                     = static_cast<std::uint32_t>(desc.Flags);

    ID3D12Device* device = nullptr;
    if (SUCCEEDED(res->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) && device) {
        info.device = device;
        device->Release();
    }
    return info;
}

} // namespace neurodragon::nr
