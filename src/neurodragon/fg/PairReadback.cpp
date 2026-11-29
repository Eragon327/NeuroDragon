#include "neurodragon/fg/PairReadback.h"

#ifdef TEST
#include <Windows.h>
#include "neurodragon/utils/Utils.h"
#define D3D12_FEATURE_DATA_D3D12_OPTIONS D3D12_FEATURE_DATA_D3D12_OPTIONS_LEGACY
#define D3D12_FEATURE_DATA_ARCHITECTURE D3D12_FEATURE_DATA_ARCHITECTURE_LEGACY
#define D3D12_RAYTRACING_GEOMETRY_DESC D3D12_RAYTRACING_GEOMETRY_DESC_LEGACY
#include <d3d12.h>
#undef D3D12_FEATURE_DATA_D3D12_OPTIONS
#undef D3D12_FEATURE_DATA_ARCHITECTURE
#undef D3D12_RAYTRACING_GEOMETRY_DESC
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>

namespace neurodragon::fg::pair {
namespace {
using Microsoft::WRL::ComPtr;
constexpr unsigned count = 5; // final stream exists only in witness runs
constexpr DXGI_FORMAT formats[count] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32_FLOAT,
                                       DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_FLOAT};
constexpr wchar_t const* suffix[count] = {L"-color.ndrw", L"-depth.ndrw", L"-rawMv.ndrw", L"-fgMv.ndrw", L"-prepDepth.ndrw"};
constexpr unsigned bpp[count] = {8, 4, 4, 4, 4};
struct Slot {
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12Resource> sources[count], buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[count]{};
    unsigned width{}, height{}, frame{}, streams{};
    UINT64 size{};
    bool signalled{};
    std::filesystem::path directory;
};
struct State {
    std::mutex mutex;
    std::array<std::unique_ptr<Slot>, 2> slots;
};
State& state() {
    // No module-detach destructor: outstanding GPU work (including a failed signal)
    // must never lose its last reference just because a final poll never happened.
    static State* const s = new State;
    return *s;
}
bool prepare(Slot& s, ID3D12Resource* const (&inputs)[count]) {
    ComPtr<ID3D12Device> dev;
    if (FAILED(s.queue->GetDevice(IID_PPV_ARGS(&dev)))) return false;
    UINT64 end = 0;
    for (unsigned i = 0; i < s.streams; ++i) {
        s.sources[i] = inputs[i];
        auto desc = inputs[i]->GetDesc();
        ComPtr<ID3D12Device> owner;
        if (FAILED(inputs[i]->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != dev.Get()
            || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Format != formats[i]
            || desc.MipLevels != 1 || desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1
            || !desc.Width || desc.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || !desc.Height
            || desc.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) return false;
        if (i == 0) { s.width = static_cast<unsigned>(desc.Width); s.height = desc.Height; }
        if (desc.Width != s.width || desc.Height != s.height) return false;
        constexpr UINT64 mask = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1;
        UINT64 base = (end + mask) & ~mask;
        UINT rows{};
        UINT64 rowBytes{}, bytes{};
        auto& fp = s.footprints[i];
        dev->GetCopyableFootprints(&desc, 0, 1, base, &fp, &rows, &rowBytes, &bytes);
        if (bytes == UINT64_MAX || rows != s.height || rowBytes != s.width * bpp[i]
            || fp.Offset != base || fp.Footprint.RowPitch < rowBytes) return false;
        end = base + UINT64(fp.Footprint.RowPitch) * rows;
    }
    s.size = end;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = end;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                             nullptr, IID_PPV_ARGS(&s.buffer)))
        || FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.fence)))
        || FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator)))
        || FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator.Get(), nullptr,
                                          IID_PPV_ARGS(&s.list)))) return false;
    D3D12_RESOURCE_BARRIER barriers[count]{};
    unsigned n = 0;
    for (auto* resource : inputs) {
        if (!resource) continue; // optional witness omitted
        unsigned j = 0;
        while (j < n && barriers[j].Transition.pResource != resource) ++j;
        if (j != n) continue;
        auto& b = barriers[n++];
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = resource;
        b.Transition.Subresource = 0;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    s.list->ResourceBarrier(n, barriers);
    for (unsigned i = 0; i < s.streams; ++i) {
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = inputs[i];
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = s.buffer.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = s.footprints[i];
        s.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    for (unsigned j = 0; j < n; ++j) std::swap(barriers[j].Transition.StateBefore, barriers[j].Transition.StateAfter);
    s.list->ResourceBarrier(n, barriers);
    return SUCCEEDED(s.list->Close());
}
struct Header {
    char magic[4];
    std::uint32_t version, width, height, format, pitch, bytesPerPixel, reserved;
};
static_assert(sizeof(Header) == 32); // Windows x64, little-endian
bool writeFiles(Slot& s) {
    D3D12_RANGE range{0, static_cast<SIZE_T>(s.size)};
    void* ptr{};
    if (FAILED(s.buffer->Map(0, &range, &ptr))) return false;
    bool ok = true;
    for (unsigned i = 0; i < s.streams && ok; ++i) {
        auto path = s.directory / (std::to_wstring(s.frame) + suffix[i]);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        Header h{{'N','D','R','W'}, 1, s.width, s.height, static_cast<unsigned>(formats[i]), s.width*bpp[i], bpp[i], 0};
        out.write(reinterpret_cast<char const*>(&h), sizeof(h));
        auto const& fp = s.footprints[i];
        auto row = static_cast<char const*>(ptr) + fp.Offset;
        for (unsigned y = 0; y < s.height && out; ++y, row += fp.Footprint.RowPitch) out.write(row, h.pitch);
        out.close();
        ok = bool(out);
    }
    D3D12_RANGE noWrites{};
    s.buffer->Unmap(0, &noWrites);
    return ok;
}
} // namespace

bool capture(void* queue, void* color, void* depth, void* rawMotion, void* taggedMotion, void* optionalPrepDepth,
             wchar_t const* directory, unsigned frame) {
    if (!queue || !color || !depth || !rawMotion || !taggedMotion || !directory || !*directory) return false;
    auto* q = static_cast<ID3D12CommandQueue*>(queue);
    if (q->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    auto& st = state();
    std::unique_lock lock(st.mutex, std::try_to_lock);
    if (!lock) return false;
    for (auto& slot : st.slots) {
        if (slot) continue;
        auto s = std::make_unique<Slot>();
        s->directory = directory;
        s->frame = frame;
        s->queue = q;
        ID3D12Resource* inputs[count] = {static_cast<ID3D12Resource*>(color), static_cast<ID3D12Resource*>(depth),
                                          static_cast<ID3D12Resource*>(rawMotion), static_cast<ID3D12Resource*>(taggedMotion),
                                          static_cast<ID3D12Resource*>(optionalPrepDepth)};
        s->streams = optionalPrepDepth ? count : count - 1;
        if (!prepare(*s, inputs)) return false;
        slot = std::move(s); // establish ownership before submission (also if Signal fails)
        ID3D12CommandList* lists[] = {slot->list.Get()};
        q->ExecuteCommandLists(1, lists);
        slot->signalled = SUCCEEDED(q->Signal(slot->fence.Get(), 1));
        if (!slot->signalled) utils::logger().warn("[fg] pair readback: signal failed frame={}; retaining slot", frame);
        return slot->signalled;
    }
    return false;
}

void poll() {
    auto& st = state();
    std::unique_lock lock(st.mutex, std::try_to_lock);
    if (!lock) return;
    for (auto& slot : st.slots) {
        if (!slot) continue;
        auto completed = slot->fence->GetCompletedValue();
        if (completed == UINT64_MAX) {
            utils::logger().warn("[fg] pair readback: device removed frame={}", slot->frame);
        } else if (!slot->signalled) {
            // A later signal on the same queue also covers the previous submission.
            slot->signalled = SUCCEEDED(slot->queue->Signal(slot->fence.Get(), 1));
            continue;
        } else if (completed == 0) {
            continue;
        } else {
            bool ok = writeFiles(*slot);
            auto dir = slot->directory.u8string();
            utils::logger().info("[fg] pair readback: complete={} directory={} frame={}", ok ? 1 : 0,
                std::string(reinterpret_cast<char const*>(dir.data()), dir.size()), slot->frame);
        }
        slot.reset();
    }
}
} // namespace neurodragon::fg::pair
#endif
