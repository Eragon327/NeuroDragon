#include "neurodragon/fg/FinalShot.h"

#include "neurodragon/probe/VvProbe.h"

#include <Windows.h>

// Same d3d12.h / engine-header reconciliation as fg/HudlessProbe.cpp and ui/Overlay.cpp.
#define D3D12_FEATURE_DATA_D3D12_OPTIONS D3D12_FEATURE_DATA_D3D12_OPTIONS_LEGACY
#define D3D12_FEATURE_DATA_ARCHITECTURE  D3D12_FEATURE_DATA_ARCHITECTURE_LEGACY
#define D3D12_RAYTRACING_GEOMETRY_DESC   D3D12_RAYTRACING_GEOMETRY_DESC_LEGACY
#include <d3d12.h>
#include <dxgi1_4.h>
#undef D3D12_FEATURE_DATA_D3D12_OPTIONS
#undef D3D12_FEATURE_DATA_ARCHITECTURE
#undef D3D12_RAYTRACING_GEOMETRY_DESC

#include "neurodragon/ui/Screenshot.h"
#include "neurodragon/utils/Utils.h"

#include <cstdint>

namespace neurodragon::fg::finalshot {
namespace {

// Upper bound on trace entries we inspect per submission; the engine's submissions are
// tens of lists, and barrierTrace() caps the copies it records anyway.
constexpr unsigned kMaxTraces = 96;

struct Pending {
    ID3D12Resource* readback{};
    UINT64          fenceValue{};
    UINT            width{};
    UINT            height{};
    UINT            rowPitch{};
    DXGI_FORMAT     format{DXGI_FORMAT_UNKNOWN};
    bool            ready{};
};

struct Copy {
    ID3D12Device*              device{};
    ID3D12CommandQueue*        queue{}; ///< not owned; latched by prepare()
    ID3D12Fence*               fence{};
    UINT64                     fenceNext{};
    ID3D12CommandAllocator*    allocator{};
    ID3D12GraphicsCommandList* list{};
    ID3D12Resource*            readback{};
    UINT                       rbWidth{};
    UINT                       rbHeight{};
    UINT                       rbPitch{};
    DXGI_FORMAT                rbFormat{DXGI_FORMAT_UNKNOWN};
    bool                       requested{};
    bool                       recorded{};
    unsigned                   logged{};
};

Copy    g;
Pending gPending{};

void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    if (!resource || before == after) {
        return;
    }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource   = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter  = after;
    list->ResourceBarrier(1, &barrier);
}

bool ensureObjects(ID3D12CommandQueue* queue) {
    if (!g.device) {
        ID3D12Device* device{};
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device) {
            return false;
        }
        g.device = device;
    }
    if (!g.fence
        && FAILED(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)))) {
        return false;
    }
    if (!g.allocator
        && FAILED(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.allocator)))) {
        return false;
    }
    if (!g.list
        && FAILED(g.device->CreateCommandList(
            0,
            D3D12_COMMAND_LIST_TYPE_DIRECT,
            g.allocator,
            nullptr,
            IID_PPV_ARGS(&g.list)
        ))) {
        return false;
    }
    // CreateCommandList leaves the list open; every record opens it via Reset().
    g.list->Close();
    return g.fence && g.allocator && g.list;
}

unsigned bytesPerPixel(DXGI_FORMAT format);

// A READBACK *texture* is the obvious object but D3D12 rejects a texture in a readback
// heap unless it is ROW_MAJOR, and even then a texture->texture CopyResource has to
// agree on layout. A plain buffer with a placed footprint is the unconditional path:
// CopyTextureRegion takes the row pitch explicitly and the same pitch is what the CPU
// maps. RowPitch must be D3D12_TEXTURE_DATA_PITCH_ALIGNMENT (256) aligned.
bool ensureReadback(UINT width, UINT height, DXGI_FORMAT format) {
    UINT const bpp      = bytesPerPixel(format);
    UINT const rowPitch = ((width * bpp) + 255u) & ~255u;
    if (g.readback && g.rbWidth == width && g.rbHeight == height && g.rbFormat == format) {
        return true;
    }
    if (gPending.ready) {
        return false; // the pending frame still points at the current buffer
    }
    if (g.readback) {
        g.readback->Release();
        g.readback = nullptr;
    }
    if (!bpp || !rowPitch) {
        return false;
    }

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width            = static_cast<UINT64>(rowPitch) * height;
    desc.Height           = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels        = 1;
    desc.Format           = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc       = {1, 0};
    desc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags            = D3D12_RESOURCE_FLAG_NONE;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    HRESULT const hr = g.device->CreateCommittedResource(
        &heap,
        D3D12_HEAP_FLAG_NONE,
        &desc,
        D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr,
        IID_PPV_ARGS(&g.readback)
    );
    if (FAILED(hr) || !g.readback) {
        if (g.logged < 3) {
            ND_DEBUG(
                "[fg] shot: readback allocation failed {}x{} fmt={} pitch={} hr=0x{:08x}",
                width,
                height,
                static_cast<unsigned>(format),
                rowPitch,
                static_cast<unsigned>(hr)
            );
            ++g.logged;
        }
        return false;
    }
    g.rbWidth  = width;
    g.rbHeight = height;
    g.rbPitch  = rowPitch;
    g.rbFormat = format;
    return true;
}

unsigned bytesPerPixel(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return 4;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return 8;
    default:
        return 0;
    }
}

bool record(ID3D12Resource* display) {
    D3D12_RESOURCE_DESC const desc = display->GetDesc();
    if (desc.SampleDesc.Count != 1 || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        return false;
    }
    if (!ensureReadback(static_cast<UINT>(desc.Width), desc.Height, desc.Format)) {
        return false;
    }
    if (bytesPerPixel(desc.Format) == 0) {
        ND_DEBUG("[fg] shot: unsupported display format {}", static_cast<unsigned>(desc.Format));
        return false;
    }
    if (FAILED(g.allocator->Reset()) || FAILED(g.list->Reset(g.allocator, nullptr))) {
        return false;
    }
    // The engine's own RT -> PRESENT transition is one of this submission's later lists
    // (that is how probe::vv found the resource), so by the time this list executes the
    // display resource is PRESENT. Leave it in PRESENT for the present that follows.
    transition(g.list, display, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource        = display;
    source.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION target{};
    target.pResource                       = g.readback;
    target.Type                            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    target.PlacedFootprint.Offset          = 0;
    target.PlacedFootprint.Footprint.Format   = desc.Format;
    target.PlacedFootprint.Footprint.Width    = static_cast<UINT>(desc.Width);
    target.PlacedFootprint.Footprint.Height   = desc.Height;
    target.PlacedFootprint.Footprint.Depth    = 1;
    target.PlacedFootprint.Footprint.RowPitch = g.rbPitch;
    g.list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
    transition(g.list, display, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    if (FAILED(g.list->Close())) {
        return false;
    }
    g.recorded = true;
    return true;
}

} // namespace

void uninstall() {
    // Deliberately does not release GPU objects (same reason as fg::hudless): the
    // process is going away and freeing in-flight D3D12 resources hung the exit before.
    g.recorded  = false;
    g.requested = false;
    gPending    = Pending{};
}

void invalidate(char const* why) {
    // The readback buffer and any in-flight list name resources of the graph that is
    // about to be rebuilt; drop them and let the next frame allocate again.
    if (gPending.ready) {
        gPending = Pending{};
    }
    if (g.readback) {
        g.readback->Release();
        g.readback = nullptr;
    }
    g.rbWidth  = 0;
    g.rbHeight = 0;
    g.rbPitch  = 0;
    g.rbFormat = DXGI_FORMAT_UNKNOWN;
    g.recorded = false;
    ND_DEBUG("[fg] shot: invalidated ({})", why);
}

void requestScreenshot() {
    g.requested = true;
}

unsigned prepare(void* queueVoid, unsigned listCount, void* const* lists, unsigned split) {
    if (g.recorded || gPending.ready) {
        return 0;
    }
    auto* const queue = static_cast<ID3D12CommandQueue*>(queueVoid);
    if (!queue || !split || split >= listCount) {
        return 0;
    }
    if (!ensureObjects(queue)) {
        if (g.logged < 3) {
            ND_DEBUG("[fg] shot: object setup failed");
            ++g.logged;
        }
        return 0;
    }

    auto*                chain = static_cast<IDXGISwapChain*>(probe::vv::swapChain());
    DXGI_SWAP_CHAIN_DESC chainDesc{};
    if (!chain || FAILED(chain->GetDesc(&chainDesc))) {
        return 0;
    }

    probe::vv::BarrierTrace traces[kMaxTraces]{};
    unsigned const          count = probe::vv::barrierTrace(nullptr, lists, listCount, traces, kMaxTraces);
    ID3D12Resource* display{};
    unsigned        insertAt{};
    for (unsigned i = 0; i < count; ++i) {
        auto const& trace = traces[i];
        if (!trace.resource || trace.before != static_cast<unsigned>(D3D12_RESOURCE_STATE_RENDER_TARGET)
            || trace.after != static_cast<unsigned>(D3D12_RESOURCE_STATE_PRESENT)) {
            continue;
        }
        auto* const            resource = static_cast<ID3D12Resource*>(trace.resource);
        D3D12_RESOURCE_DESC const desc  = resource->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || desc.Width != chainDesc.BufferDesc.Width || desc.Height != chainDesc.BufferDesc.Height
            || desc.Format != chainDesc.BufferDesc.Format) {
            continue;
        }
        unsigned index = 0;
        for (; index < listCount && lists[index] != trace.list; ++index) {
        }
        if (index == listCount) {
            continue; // the transition list is not part of this submission
        }
        display  = resource;
        insertAt = index + 1;
        break;
    }
    if (!display) {
        if (g.logged < 3) {
            ND_DEBUG("[fg] shot: no display trace in submission split={}/{} (traces={})", split, listCount, count);
            ++g.logged;
        }
        return 0;
    }
    if (!record(display)) {
        return 0;
    }
    g.queue = queue;
    g.logged += 0;
    if (g.logged++ < 6) {
        D3D12_RESOURCE_DESC const desc = display->GetDesc();
        ND_DEBUG(
            "[fg] shot: record split={}/{} resource={} {}x{} fmt={}",
            split,
            listCount,
            static_cast<void*>(display),
            static_cast<unsigned>(desc.Width),
            desc.Height,
            static_cast<unsigned>(desc.Format)
        );
    }
    return insertAt;
}

void drop() {
    g.recorded = false;
}

void* list() {
    return g.recorded ? g.list : nullptr;
}

void submitted() {
    if (!g.recorded || !g.queue || !g.fence) {
        return;
    }
    UINT64 const value = ++g.fenceNext;
    g.recorded = false;
    if (FAILED(g.queue->Signal(g.fence, value))) {
        return;
    }
    gPending.readback   = g.readback;
    gPending.fenceValue = value;
    gPending.width      = g.rbWidth;
    gPending.height     = g.rbHeight;
    gPending.rowPitch   = g.rbPitch;
    gPending.format     = g.rbFormat;
    gPending.ready      = true;
}

bool pending() {
    return gPending.ready;
}

Shot publishIfRequested(std::wstring const& directory) {
    if (!g.requested) {
        // No screenshot wanted this frame: drop any completed copy so the next frame
        // can record again.
        gPending = Pending{};
        return {};
    }
    if (!gPending.ready) {
        return {Shot::Status::Waiting, {}}; // no completed copy yet
    }
    g.requested = false;
    if (!gPending.readback || !g.fence) {
        return {Shot::Status::Failed, {}};
    }
    if (g.fence->GetCompletedValue() < gPending.fenceValue) {
        HANDLE const event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) {
            return {Shot::Status::Failed, {}};
        }
        bool done = false;
        if (SUCCEEDED(g.fence->SetEventOnCompletion(gPending.fenceValue, event))) {
            done = ::WaitForSingleObject(event, 4000) == WAIT_OBJECT_0;
        }
        ::CloseHandle(event);
        if (!done || g.fence->GetCompletedValue() < gPending.fenceValue) {
            ND_DEBUG("[fg] shot: fence {} did not signal", gPending.fenceValue);
            gPending = Pending{};
            return {Shot::Status::Failed, {}};
        }
    }

    void* mapped{};
    // nullptr = "the CPU may read the whole resource"; an empty range would claim it
    // reads nothing, which is exactly wrong for a readback.
    if (FAILED(gPending.readback->Map(0, nullptr, &mapped)) || !mapped) {
        ND_DEBUG("[fg] shot: map failed");
        gPending = Pending{};
        return {Shot::Status::Failed, {}};
    }
    auto bgra = ui::screenshot::convertToBgra8(
        static_cast<std::uint8_t const*>(mapped),
        gPending.rowPitch,
        gPending.width,
        gPending.height,
        static_cast<unsigned>(gPending.format)
    );
    D3D12_RANGE writeRange{};
    gPending.readback->Unmap(0, &writeRange);

    UINT const width  = gPending.width;
    UINT const height = gPending.height;
    gPending          = Pending{};
    if (bgra.empty()) {
        return {Shot::Status::Failed, {}};
    }
    // The product naming (timestamped) is the screenshot module's; finalshot only
    // supplies the pixels.
    std::wstring const path = ui::screenshot::saveBgra8(std::move(bgra), width, height, directory);
    if (path.empty()) {
        return {Shot::Status::Failed, {}};
    }
    ND_DEBUG("[fg] shot: file={} {}x{}", ::neurodragon::utils::toUtf8(path), width, height);
    return {Shot::Status::Written, path};
}
} // namespace neurodragon::fg::finalshot
