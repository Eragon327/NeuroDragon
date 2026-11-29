#include "neurodragon/fg/FrameRecorder.h"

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
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace neurodragon::fg::recorder {
namespace {
using Microsoft::WRL::ComPtr;

constexpr unsigned    kStreams  = 3; // colour, depth, engine MV
constexpr DXGI_FORMAT kFormats[kStreams] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32_FLOAT,
                                            DXGI_FORMAT_R16G16_FLOAT};
constexpr unsigned    kBpp[kStreams]     = {8, 4, 4};
constexpr unsigned    kSlots             = 8;
constexpr unsigned    kMaxFrames         = 480;  // ~2.7 GB at 1920x1080 render size
constexpr unsigned    kMinFrames         = 60;

struct Slot {
    ComPtr<ID3D12CommandAllocator>    allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence>               fence;
    ComPtr<ID3D12Resource>            buffer;
    ComPtr<ID3D12Resource>            sources[kStreams]; // held until the copy's fence passes
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[kStreams]{};
    UINT64      size{}, value{};
    unsigned    width{}, height{}, sequence{};
    bool        busy{};
    std::string meta;
};

enum class Phase { Idle, Armed, Recording, Draining, Writing };

struct State {
    std::mutex                mutex;
    Phase                     phase{Phase::Idle};
    unsigned                  seconds{};
    ULONGLONG                 start{}, stampUntil{};
    std::array<Slot, kSlots>  slots;
    unsigned                  srcW{}, srcH{}, w{}, h{};
    size_t                    frameBytes{};
    unsigned                  capacity{}, count{}, drops{}, lost{};
    std::vector<std::uint8_t> store;
    std::vector<std::string>  metas;
    std::thread               writer;
    std::string               lastStatus;
};
State& st() {
    static State* const s = new State; // outstanding GPU work must never lose its owner
    return *s;
}
std::atomic<unsigned> gSequence{0};
std::atomic<bool>     gWanted{false};

std::uint8_t const* toneLut() {
    static std::uint8_t lut[65536];
    static bool         ready = false;
    if (!ready) {
        for (unsigned bits = 0; bits < 65536; ++bits) {
            unsigned const sign = bits >> 15, exponent = (bits >> 10) & 31, mantissa = bits & 1023;
            float value;
            if (exponent == 0) value = std::ldexp(static_cast<float>(mantissa), -24);
            else if (exponent == 31) value = 0.0f; // inf/nan -> black, visible as a hole
            else value = std::ldexp(static_cast<float>(mantissa | 1024), static_cast<int>(exponent) - 25);
            if (sign || !(value > 0.0f)) value = 0.0f;
            float const t = value / (1.0f + value);
            lut[bits]     = static_cast<std::uint8_t>(std::lround(std::pow(t, 1.0f / 2.2f) * 255.0f));
        }
        ready = true;
    }
    return lut;
}

bool prepareSlot(Slot& s, ID3D12CommandQueue* queue, ID3D12Resource* const (&inputs)[kStreams]) {
    ComPtr<ID3D12Device> dev;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev)))) return false;
    unsigned width = 0, height = 0;
    D3D12_RESOURCE_DESC descs[kStreams]{};
    for (unsigned i = 0; i < kStreams; ++i) {
        descs[i] = inputs[i]->GetDesc();
        auto const& d = descs[i];
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Format != kFormats[i] || d.MipLevels != 1
            || d.DepthOrArraySize != 1 || d.SampleDesc.Count != 1 || d.Width < 2 || d.Height < 2) return false;
        if (i == 0) { width = static_cast<unsigned>(d.Width); height = d.Height; }
        if (d.Width != width || d.Height != height) return false;
    }
    if (!s.buffer || s.width != width || s.height != height) {
        UINT64 end = 0;
        for (unsigned i = 0; i < kStreams; ++i) {
            constexpr UINT64 mask = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1;
            UINT64 const base = (end + mask) & ~mask;
            UINT rows{};
            UINT64 rowBytes{}, bytes{};
            dev->GetCopyableFootprints(&descs[i], 0, 1, base, &s.footprints[i], &rows, &rowBytes, &bytes);
            if (bytes == UINT64_MAX || rows != height || rowBytes != width * kBpp[i]) return false;
            end = base + UINT64(s.footprints[i].Footprint.RowPitch) * rows;
        }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width     = end;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
        desc.Layout    = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        s.buffer.Reset();
        if (FAILED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, IID_PPV_ARGS(&s.buffer)))) return false;
        s.size   = end;
        s.width  = width;
        s.height = height;
    }
    if (!s.fence && FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.fence)))) return false;
    if (!s.allocator) {
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator)))
            || FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator.Get(), nullptr,
                                              IID_PPV_ARGS(&s.list)))) return false;
    } else if (FAILED(s.allocator->Reset()) || FAILED(s.list->Reset(s.allocator.Get(), nullptr))) {
        return false;
    }
    // Same state contract as the proven pair capture (fg/PairReadback.cpp).
    D3D12_RESOURCE_BARRIER barriers[kStreams]{};
    unsigned n = 0;
    for (auto* resource : inputs) {
        unsigned j = 0;
        while (j < n && barriers[j].Transition.pResource != resource) ++j;
        if (j != n) continue;
        auto& b = barriers[n++];
        b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource   = resource;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    s.list->ResourceBarrier(n, barriers);
    for (unsigned i = 0; i < kStreams; ++i) {
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource       = inputs[i];
        src.Type            = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource       = s.buffer.Get();
        dst.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = s.footprints[i];
        s.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    for (unsigned j = 0; j < n; ++j) std::swap(barriers[j].Transition.StateBefore, barriers[j].Transition.StateAfter);
    s.list->ResourceBarrier(n, barriers);
    return SUCCEEDED(s.list->Close());
}

// Half resolution by point sampling (top-left texel of each 2x2): values stay the
// engine's own (no averaging across an MV or depth edge).
void decimate(State& state, Slot& s, std::uint8_t* out) {
    D3D12_RANGE range{0, static_cast<SIZE_T>(s.size)};
    void* mapped{};
    if (FAILED(s.buffer->Map(0, &range, &mapped))) {
        std::memset(out, 0, state.frameBytes);
        return;
    }
    auto const* base = static_cast<std::uint8_t const*>(mapped);
    auto const* lut  = toneLut();
    unsigned const w = state.w, h = state.h;
    std::uint8_t* color = out;
    auto* depth = reinterpret_cast<float*>(out + size_t(w) * h * 3);
    auto* mv    = reinterpret_cast<std::uint16_t*>(out + size_t(w) * h * 7);
    for (unsigned y = 0; y < h; ++y) {
        auto const* c = reinterpret_cast<std::uint16_t const*>(base + s.footprints[0].Offset
                                                                + size_t(2 * y) * s.footprints[0].Footprint.RowPitch);
        auto const* d = reinterpret_cast<float const*>(base + s.footprints[1].Offset
                                                       + size_t(2 * y) * s.footprints[1].Footprint.RowPitch);
        auto const* m = reinterpret_cast<std::uint16_t const*>(base + s.footprints[2].Offset
                                                               + size_t(2 * y) * s.footprints[2].Footprint.RowPitch);
        for (unsigned x = 0; x < w; ++x) {
            size_t const i = size_t(y) * w + x;
            color[i * 3 + 0] = lut[c[8 * x + 0]];
            color[i * 3 + 1] = lut[c[8 * x + 1]];
            color[i * 3 + 2] = lut[c[8 * x + 2]];
            depth[i]         = d[2 * x];
            mv[i * 2 + 0]    = m[4 * x + 0];
            mv[i * 2 + 1]    = m[4 * x + 1];
        }
    }
    D3D12_RANGE none{};
    s.buffer->Unmap(0, &none);
}

void writeRun(State* state) {
    std::error_code ec;
    auto root = std::filesystem::temp_directory_path(ec) / "NeuroDragon" / "FGRec";
    std::filesystem::create_directories(root, ec);
    auto dir = root / fmt::format("{}-{}", GetCurrentProcessId(), GetTickCount64());
    std::filesystem::create_directories(dir, ec);
    bool ok = !ec;
    if (ok) {
        std::ofstream bin(dir / "frames.bin", std::ios::binary | std::ios::trunc);
        size_t const total = state->frameBytes * state->count;
        for (size_t off = 0; off < total && bin; off += (64u << 20)) {
            bin.write(reinterpret_cast<char const*>(state->store.data() + off),
                      static_cast<std::streamsize>(std::min<size_t>(64u << 20, total - off)));
        }
        ok = bool(bin);
        std::ofstream index(dir / "index.jsonl", std::ios::binary | std::ios::trunc);
        for (unsigned i = 0; i < state->count; ++i) index << "{\"i\":" << i << ',' << state->metas[i].substr(1) << '\n';
        std::ofstream header(dir / "header.json", std::ios::binary | std::ios::trunc);
        size_t const px = size_t(state->w) * state->h;
        header << fmt::format(
            R"({{"version":1,"width":{},"height":{},"srcWidth":{},"srcHeight":{},"frames":{},"drops":{},"frameBytes":{},)"
            R"("layout":[["color","rgb8",0,{}],["depth","f32",{},{}],["mv","f16x2",{},{}]],)"
            R"("note":"half-resolution point samples of the prepared SR input colour (tone-mapped x/(1+x), gamma 2.2), standard-Z depth and the engine MV in render pixels, current to previous"}})",
            state->w, state->h, state->srcW, state->srcH, state->count, state->drops, state->frameBytes,
            px * 3, px * 3, px * 4, px * 7, px * 4);
        ok = ok && bool(index) && bool(header);
    }
    auto const u8 = dir.u8string();
    std::string const path(reinterpret_cast<char const*>(u8.data()), u8.size());
    utils::logger().info("[fg] recorder: written ok={} frames={} drops={} lost={} bytes={} dir={}", ok ? 1 : 0,
                         state->count, state->drops, state->lost, state->frameBytes * state->count, path);
    std::lock_guard lock(state->mutex);
    std::vector<std::uint8_t>().swap(state->store);
    std::vector<std::string>().swap(state->metas);
    state->lastStatus = fmt::format("{} {} frames -> {}", ok ? "written" : "WRITE FAILED", state->count, path);
    state->phase      = Phase::Idle;
}

bool allocate(State& s, unsigned srcW, unsigned srcH) {
    s.srcW = srcW;
    s.srcH = srcH;
    s.w    = srcW / 2;
    s.h    = srcH / 2;
    s.frameBytes = size_t(s.w) * s.h * 11; // rgb8 + f32 + 2xf16
    unsigned want = kMaxFrames;
    while (want >= kMinFrames) {
        try {
            s.store.resize(s.frameBytes * want);
            s.metas.reserve(want);
            s.capacity = want;
            return true;
        } catch (std::bad_alloc const&) {
            std::vector<std::uint8_t>().swap(s.store);
            want /= 2;
        }
    }
    return false;
}

} // namespace

void arm(unsigned seconds) {
    auto& s = st();
    std::lock_guard lock(s.mutex);
    if (s.phase != Phase::Idle) {
        utils::logger().info("[fg] recorder: arm ignored phase={}", static_cast<int>(s.phase));
        return;
    }
    if (s.writer.joinable()) s.writer.join();
    s.phase   = Phase::Armed;
    gWanted.store(true, std::memory_order_relaxed);
    s.seconds = seconds;
    s.count = s.drops = s.lost = s.capacity = 0;
    utils::logger().info("[fg] recorder: armed seconds={}", seconds);
}

bool wanted() { return gWanted.load(std::memory_order_relaxed); }

void noteSequence(unsigned sequence) { gSequence.store(sequence, std::memory_order_relaxed); }

void record(void* queue, void* color, void* depth, void* motion, unsigned sequence, std::string meta) {
    auto& s = st();
    std::lock_guard lock(s.mutex);
    if (s.phase != Phase::Armed && s.phase != Phase::Recording) return;
    if (!queue || !color || !depth || !motion) {
        ++s.lost;
        return;
    }
    auto* q = static_cast<ID3D12CommandQueue*>(queue);
    if (s.phase == Phase::Armed) {
        auto const desc = static_cast<ID3D12Resource*>(color)->GetDesc();
        if (!allocate(s, static_cast<unsigned>(desc.Width), desc.Height)) {
            utils::logger().error("[fg] recorder: RAM allocation failed; disarmed");
            gWanted.store(false, std::memory_order_relaxed);
            s.phase = Phase::Idle;
            return;
        }
        s.phase      = Phase::Recording;
        s.start      = GetTickCount64();
        s.stampUntil = s.start + s.seconds * 1000ull + 1000;
        utils::logger().info("[fg] recorder: start frame={} src={}x{} stored={}x{} capacity={} bytes={}", sequence,
                             s.srcW, s.srcH, s.w, s.h, s.capacity, s.frameBytes * s.capacity);
    }
    if (s.count + [&] { unsigned b = 0; for (auto& sl : s.slots) b += sl.busy; return b; }() >= s.capacity) return;
    Slot* free = nullptr;
    for (auto& slot : s.slots) {
        if (!slot.busy) { free = &slot; break; }
    }
    if (!free) {
        ++s.drops;
        return;
    }
    ID3D12Resource* inputs[kStreams] = {static_cast<ID3D12Resource*>(color), static_cast<ID3D12Resource*>(depth),
                                        static_cast<ID3D12Resource*>(motion)};
    if (inputs[0]->GetDesc().Width != s.srcW || inputs[0]->GetDesc().Height != s.srcH || !prepareSlot(*free, q, inputs)) {
        ++s.lost;
        return;
    }
    ID3D12CommandList* lists[] = {free->list.Get()};
    q->ExecuteCommandLists(1, lists);
    if (FAILED(q->Signal(free->fence.Get(), ++free->value))) {
        ++s.lost;
        return; // the list may still run; the slot stays idle only because its fence never moves
    }
    for (unsigned i = 0; i < kStreams; ++i) free->sources[i] = inputs[i];
    free->busy     = true;
    free->sequence = sequence;
    free->meta     = std::move(meta);
}

void poll() {
    auto& s = st();
    std::lock_guard lock(s.mutex);
    if (s.phase != Phase::Recording && s.phase != Phase::Draining) return;
    unsigned busy = 0;
    for (auto& slot : s.slots) {
        if (!slot.busy) continue;
        UINT64 const done = slot.fence->GetCompletedValue();
        if (done == UINT64_MAX) {
            utils::logger().warn("[fg] recorder: device removed; run aborted");
            gWanted.store(false, std::memory_order_relaxed);
            s.phase = Phase::Idle;
            std::vector<std::uint8_t>().swap(s.store);
            return;
        }
        if (done < slot.value) {
            ++busy;
            continue;
        }
        if (s.count < s.capacity) {
            decimate(s, slot, s.store.data() + s.frameBytes * s.count);
            s.metas.push_back(slot.meta);
            ++s.count;
        }
        slot.busy = false;
        for (auto& source : slot.sources) source.Reset();
    }
    if (s.phase == Phase::Recording
        && (GetTickCount64() - s.start >= s.seconds * 1000ull || s.count + busy >= s.capacity)) {
        s.phase = Phase::Draining;
        gWanted.store(false, std::memory_order_relaxed);
        utils::logger().info("[fg] recorder: stop frames={} drops={} lost={} elapsedMs={}", s.count + busy, s.drops,
                             s.lost, GetTickCount64() - s.start);
    }
    if (s.phase == Phase::Draining && busy == 0) {
        s.phase = Phase::Writing;
        if (s.writer.joinable()) s.writer.join();
        s.writer = std::thread(writeRun, &s);
    }
}

bool stamp(unsigned* value) {
    auto& s = st();
    std::lock_guard lock(s.mutex);
    bool const on = s.phase == Phase::Recording || s.phase == Phase::Draining
                 || (s.stampUntil && GetTickCount64() < s.stampUntil);
    *value = gSequence.load(std::memory_order_relaxed);
    return on;
}

std::string status() {
    auto& s = st();
    std::lock_guard lock(s.mutex);
    switch (s.phase) {
    case Phase::Armed: return "armed: waits for the next tagged world frame";
    case Phase::Recording:
        return fmt::format("recording {:.1f}/{} s, {} frames, {} dropped", (GetTickCount64() - s.start) / 1000.0,
                           s.seconds, s.count, s.drops);
    case Phase::Draining: return "finishing copies";
    case Phase::Writing: return fmt::format("writing {} frames to disk...", s.count);
    default: return s.lastStatus;
    }
}

void release() {
    auto& s = st();
    std::thread writer;
    {
        std::lock_guard lock(s.mutex);
        writer = std::move(s.writer);
    }
    if (writer.joinable()) writer.join();
}

} // namespace neurodragon::fg::recorder
#endif
