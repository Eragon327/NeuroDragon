#include "neurodragon/fg/MotionSanitize.h"

#include <Windows.h>
#include "neurodragon/utils/Utils.h"
#define D3D12_FEATURE_DATA_D3D12_OPTIONS D3D12_FEATURE_DATA_D3D12_OPTIONS_LEGACY
#define D3D12_FEATURE_DATA_ARCHITECTURE D3D12_FEATURE_DATA_ARCHITECTURE_LEGACY
#define D3D12_RAYTRACING_GEOMETRY_DESC D3D12_RAYTRACING_GEOMETRY_DESC_LEGACY
#include <d3d12.h>
#include <d3dcompiler.h>
#undef D3D12_FEATURE_DATA_D3D12_OPTIONS
#undef D3D12_FEATURE_DATA_ARCHITECTURE
#undef D3D12_RAYTRACING_GEOMETRY_DESC

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace neurodragon::fg::sanitize {
namespace {

// Root constants: W, H, HasMatrix, Floor (float bits), then the rows R0..R3 of clipToPrevClip.
char const* kSanitizeShader = R"hlsl(
cbuffer Params : register(b0) { uint W; uint H; uint HasMatrix; float Floor; float4 R0; float4 R1; float4 R2; float4 R3; };
Texture2D<float2> Motion : register(t0);
Texture2D<float> Depth : register(t1);
RWTexture2D<float2> Output : register(u0);
RWByteAddressBuffer Counter : register(u1);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= W || id.y >= H) return;
    float2 mv = Motion.Load(int3(id.xy, 0));
    uint2 bits = asuint(mv) & 0x7f800000u; // exponent all ones = inf or nan (isnan() may be folded away)
    bool bad = any(bits == 0x7f800000u);
    if (!bad) {
        float limit = 0.5 * (float)W;
        if (HasMatrix != 0u) {
            float2 p = float2((float)id.x + 0.5, (float)id.y + 0.5);
            float z = Depth.Load(int3(id.xy, 0));
            float4 clip = float4(2.0 * p.x / (float)W - 1.0, 1.0 - 2.0 * p.y / (float)H, z, 1.0);
            float4 q = clip.x * R0 + clip.y * R1 + clip.z * R2 + clip.w * R3;
            if (q.w > 1e-6) {
                float2 cam = float2((q.x / q.w + 1.0) * 0.5 * (float)W, (1.0 - q.y / q.w) * 0.5 * (float)H) - p;
                bad = length(cam - mv) > max(Floor, length(cam));
            } else {
                bad = length(mv) > limit; // the point cannot be reprojected: only the size test is left
            }
        } else {
            bad = length(mv) > limit;
        }
    }
    if (bad) Counter.InterlockedAdd(0, 1);
    Output[id.xy] = bad ? float2(0, 0) : mv;
}
)hlsl";

constexpr float    kFloorPixels = 96.0f;
constexpr unsigned kSlots       = 3;
// Raw buffer views must start on D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT (16 bytes); a view at
// byte 4 or 8 is an invalid call and the runtime removes the device (EXP-0241 crash,
// removed reason 0x887a0001). One 256-byte cell per slot keeps every offset aligned.
constexpr unsigned kCell        = 256;
static_assert(kCell % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT == 0);

std::mutex                gMutex;
// EXP-0251: off by default. The rule was written when the engine's actor vectors were
// wrong at the source (EXP-0244..0247); EXP-0249/0250 fixed them where they are handed to
// the frame extractor, and on the corrected recording (EXP-0250) this rule repairs 45 px
// and kills 161 correct ones. It stays as an A/B switch, not as a correction.
std::atomic<bool>         gEnabled{false};
ID3D12RootSignature*      gRoot{};
ID3D12PipelineState*      gPso{};
ID3D12DescriptorHeap*     gHeap{};
ID3D12Resource*           gOutput{};
ID3D12Resource*           gCounter{};   // kSlots uints, default heap, UAV
ID3D12Resource*           gZero{};      // 4 zero bytes, upload heap
ID3D12Resource*           gReadback{};  // kSlots uints, readback heap, persistently mapped
std::uint32_t const*      gCounts{};
unsigned                  gWidth{}, gHeight{}, gIncrement{};
D3D12_RESOURCE_STATES     gState        = D3D12_RESOURCE_STATE_COMMON;
D3D12_RESOURCE_STATES     gCounterState = D3D12_RESOURCE_STATE_COMMON;
bool                      gFailed{};

struct Window {
    ULONGLONG start{};
    unsigned  frames{}, flaggedFrames{}, maxFlagged{}, noMatrix{};
    unsigned long long total{};
} gWindow;

template <class T> void drop(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

void clear() {
    if (gReadback && gCounts) gReadback->Unmap(0, nullptr);
    gCounts = nullptr;
    drop(gReadback);
    drop(gZero);
    drop(gCounter);
    drop(gOutput);
    drop(gHeap);
    drop(gPso);
    drop(gRoot);
    gWidth = gHeight = gIncrement = 0;
    gState = gCounterState = D3D12_RESOURCE_STATE_COMMON;
}

ID3D12Resource* buffer(ID3D12Device* device, D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES state,
                       D3D12_RESOURCE_FLAGS flags) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width     = size;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Layout    = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags     = flags;
    ID3D12Resource* out = nullptr;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&out))))
        return nullptr;
    return out;
}

bool ensure(ID3D12Device* device, unsigned width, unsigned height) {
    if (gOutput && gWidth == width && gHeight == height) return true;
    clear();
    HMODULE const compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    HMODULE const d3d      = GetModuleHandleW(L"d3d12.dll");
    if (!compiler || !d3d) return false;
    auto compile   = reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile"));
    auto serialize = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(d3d, "D3D12SerializeRootSignature"));
    if (!compile || !serialize) return false;
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType      = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 2;
    ranges[1].RangeType      = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 2;
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 20;
    for (unsigned i = 0; i < 2; ++i) {
        params[i + 1].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[i + 1].DescriptorTable.NumDescriptorRanges = 1;
        params[i + 1].DescriptorTable.pDescriptorRanges   = &ranges[i];
    }
    D3D12_ROOT_SIGNATURE_DESC root{};
    root.NumParameters = 3;
    root.pParameters   = params;
    ID3DBlob* code  = nullptr;
    ID3DBlob* error = nullptr;
    HRESULT   hr    = serialize(&root, D3D_ROOT_SIGNATURE_VERSION_1, &code, &error);
    if (error) error->Release();
    if (FAILED(hr) || !code) return false;
    hr = device->CreateRootSignature(0, code->GetBufferPointer(), code->GetBufferSize(), IID_PPV_ARGS(&gRoot));
    code->Release();
    if (FAILED(hr)) return false;
    code = error = nullptr;
    hr = compile(kSanitizeShader, std::strlen(kSanitizeShader), "FG MV sanitize", nullptr, nullptr, "main", "cs_5_0", 0,
                 0, &code, &error);
    if (error) {
        utils::logger().warn("[fg] mv sanitize shader: {}", static_cast<char const*>(error->GetBufferPointer()));
        error->Release();
    }
    if (FAILED(hr) || !code) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = gRoot;
    pso.CS             = {code->GetBufferPointer(), code->GetBufferSize()};
    hr                 = device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&gPso));
    code->Release();
    if (FAILED(hr)) return false;
    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors = 4 * kSlots;
    heap.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&gHeap)))) return false;
    gIncrement = device->GetDescriptorHandleIncrementSize(heap.Type);
    D3D12_RESOURCE_DESC texture{};
    texture.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width            = width;
    texture.Height           = height;
    texture.DepthOrArraySize = texture.MipLevels = 1;
    texture.Format           = DXGI_FORMAT_R16G16_FLOAT;
    texture.SampleDesc.Count = 1;
    texture.Flags            = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES properties{};
    properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_COMMON,
                                               nullptr, IID_PPV_ARGS(&gOutput))))
        return false;
    gCounter  = buffer(device, D3D12_HEAP_TYPE_DEFAULT, kCell * kSlots, D3D12_RESOURCE_STATE_COMMON,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    gZero     = buffer(device, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
    gReadback = buffer(device, D3D12_HEAP_TYPE_READBACK, kCell * kSlots, D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_FLAG_NONE);
    if (!gCounter || !gZero || !gReadback) return false;
    void* zero = nullptr;
    D3D12_RANGE none{};
    if (FAILED(gZero->Map(0, &none, &zero))) return false;
    std::memset(zero, 0, 256);
    gZero->Unmap(0, nullptr);
    void* counts = nullptr;
    if (FAILED(gReadback->Map(0, nullptr, &counts))) return false;
    gCounts = static_cast<std::uint32_t const*>(counts);
    gWidth  = width;
    gHeight = height;
    return true;
}

void barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES& state,
             D3D12_RESOURCE_STATES after) {
    if (state == after) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = resource;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = state;
    b.Transition.StateAfter  = after;
    list->ResourceBarrier(1, &b);
    state = after;
}

// The counter of the frame that last used `slot` (three slots, so two frames back: the
// value can be one frame stale but never belongs to a different slot).
void account(unsigned slot, bool hadMatrix) {
    auto&           w   = gWindow;
    ULONGLONG const now = GetTickCount64();
    if (!w.start) w.start = now;
    unsigned const flagged = gCounts ? gCounts[slot * (kCell / 4)] : 0;
    ++w.frames;
    w.total += flagged;
    if (flagged) ++w.flaggedFrames;
    if (flagged > w.maxFlagged) w.maxFlagged = flagged;
    if (!hadMatrix) ++w.noMatrix;
    if (now - w.start >= 2000) {
        utils::logger().info(
            "[fg] mv sanitize: window frames={} flaggedFrames={} maxFlaggedPx={} meanFlaggedPx={} noMatrix={} floor={:.0f}",
            w.frames, w.flaggedFrames, w.maxFlagged, w.frames ? w.total / w.frames : 0ull, w.noMatrix, kFloorPixels);
        w = {};
        w.start = now;
    }
}

} // namespace

void setEnabled(bool enabled) {
    gEnabled.store(enabled, std::memory_order_relaxed);
    utils::logger().info("[fg] mv sanitize: enabled={}", enabled ? 1 : 0);
}
bool enabled() { return gEnabled.load(std::memory_order_relaxed); }

void* record(void* commandList, void* motion, void* depth, float const* reprojection, unsigned width, unsigned height,
             unsigned slot) {
    if (!gEnabled.load(std::memory_order_relaxed) || !commandList || !motion || !depth || !width || !height) return motion;
    std::lock_guard lock(gMutex);
    if (gFailed) return motion;
    auto*         list = static_cast<ID3D12GraphicsCommandList*>(commandList);
    ID3D12Device* device = nullptr;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return motion;
    bool const ready = ensure(device, width, height);
    if (!ready) {
        device->Release();
        clear();
        gFailed = true; // one attempt per process: never retry a broken setup per frame
        utils::logger().error("[fg] mv sanitize: setup failed; DLSS-G keeps the raw engine MV");
        return motion;
    }
    static bool announced = false;
    if (!announced) {
        announced = true;
        utils::logger().info("[fg] mv sanitize: active size={}x{} floor={:.0f}", width, height, kFloorPixels);
    }
    slot %= kSlots;
    account(slot, reprojection != nullptr);
    auto cpu = gHeap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = gHeap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(slot * 4) * gIncrement;
    gpu.ptr += static_cast<UINT64>(slot * 4) * gIncrement;
    D3D12_CPU_DESCRIPTOR_HANDLE h = cpu;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels     = 1;
    srv.Format                  = DXGI_FORMAT_R16G16_FLOAT;
    device->CreateShaderResourceView(static_cast<ID3D12Resource*>(motion), &srv, h);
    h.ptr += gIncrement;
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    device->CreateShaderResourceView(static_cast<ID3D12Resource*>(depth), &srv, h);
    h.ptr += gIncrement;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format        = DXGI_FORMAT_R16G16_FLOAT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(gOutput, nullptr, &uav, h);
    h.ptr += gIncrement;
    D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
    raw.Format                   = DXGI_FORMAT_R32_TYPELESS;
    raw.ViewDimension            = D3D12_UAV_DIMENSION_BUFFER;
    raw.Buffer.FirstElement      = slot * (kCell / 4); // in 32-bit elements: byte offset slot*256
    raw.Buffer.NumElements       = 4;
    raw.Buffer.Flags             = D3D12_BUFFER_UAV_FLAG_RAW;
    device->CreateUnorderedAccessView(gCounter, nullptr, &raw, h);
    device->Release();

    barrier(list, gCounter, gCounterState, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(gCounter, slot * UINT64(kCell), gZero, 0, 16);
    barrier(list, gCounter, gCounterState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(list, gOutput, gState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetDescriptorHeaps(1, &gHeap);
    list->SetComputeRootSignature(gRoot);
    std::uint32_t params[20]{};
    params[0] = width;
    params[1] = height;
    params[2] = reprojection ? 1u : 0u;
    float const floor = kFloorPixels;
    std::memcpy(&params[3], &floor, 4);
    if (reprojection) std::memcpy(&params[4], reprojection, 16 * sizeof(float));
    list->SetComputeRoot32BitConstants(0, 20, params, 0);
    list->SetComputeRootDescriptorTable(1, gpu);
    gpu.ptr += 2ull * gIncrement;
    list->SetComputeRootDescriptorTable(2, gpu);
    list->SetPipelineState(gPso);
    list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    barrier(list, gOutput, gState, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    barrier(list, gCounter, gCounterState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(gReadback, slot * UINT64(kCell), gCounter, slot * UINT64(kCell), 16);
    return gOutput;
}

void release() {
    std::lock_guard lock(gMutex);
    clear();
    gWindow = {};
}

} // namespace neurodragon::fg::sanitize
