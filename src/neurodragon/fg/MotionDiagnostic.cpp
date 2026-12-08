#include "neurodragon/fg/MotionDiagnostic.h"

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

namespace neurodragon::fg::diagnostic {
namespace {

char const* kFgMotionShader = R"hlsl(
cbuffer Params : register(b0) { uint W; uint H; uint Mode; uint Pad; };
Texture2D<float2> Motion : register(t0);
RWTexture2D<float2> Output : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= W || id.y >= H) return;
    float2 mv = Motion.Load(int3(id.xy, 0));
    if (id.y >= (H * 3u) / 5u) {
        if (Mode == 2u) mv = float2(0, 0);
        if (Mode == 3u) mv = -mv;
        if (Mode == 4u) mv = float2(32, 0);
        if (Mode == 5u) mv = float2(0, 32);
    }
    Output[id.xy] = mv;
}
)hlsl";

std::mutex gMutex;
Mode gMode{};
std::atomic<bool> gActive{false};
ULONGLONG gDeadline{};
ID3D12RootSignature* gRoot{};
ID3D12PipelineState* gPso{};
ID3D12DescriptorHeap* gHeap{};
ID3D12Resource* gOutput{};
unsigned gWidth{}, gHeight{}, gIncrement{};
D3D12_RESOURCE_STATES gState = D3D12_RESOURCE_STATE_COMMON;
unsigned gLoggedMode = ~0u;

void clear() {
    if (gOutput) gOutput->Release();
    if (gHeap) gHeap->Release();
    if (gPso) gPso->Release();
    if (gRoot) gRoot->Release();
    gOutput = nullptr;
    gHeap = nullptr;
    gPso = nullptr;
    gRoot = nullptr;
    gWidth = gHeight = gIncrement = 0;
    gState = D3D12_RESOURCE_STATE_COMMON;
    gLoggedMode = ~0u;
}

bool ensure(ID3D12Device* device, unsigned width, unsigned height) {
    if (gOutput && gWidth == width && gHeight == height) return true;
    clear();
    HMODULE const d3d = GetModuleHandleW(L"d3d12.dll");
    if (!d3d) return false;
    auto serialize = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(d3d, "D3D12SerializeRootSignature"));
    if (!serialize) return false;
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 4;
    for (unsigned i = 0; i < 2; ++i) {
        params[i + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[i + 1].DescriptorTable.NumDescriptorRanges = 1;
        params[i + 1].DescriptorTable.pDescriptorRanges = &ranges[i];
    }
    D3D12_ROOT_SIGNATURE_DESC root{};
    root.NumParameters = 3;
    root.pParameters = params;
    ID3DBlob* code = nullptr;
    ID3DBlob* error = nullptr;
    HRESULT hr = serialize(&root, D3D_ROOT_SIGNATURE_VERSION_1, &code, &error);
    if (error) error->Release();
    if (FAILED(hr) || !code) return false;
    hr = device->CreateRootSignature(0, code->GetBufferPointer(), code->GetBufferSize(), IID_PPV_ARGS(&gRoot));
    code->Release();
    if (FAILED(hr)) return false;
    code = error = nullptr;
    HMODULE const compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!compiler) return false;
    auto compile = reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile"));
    hr = compile ? compile(kFgMotionShader, std::strlen(kFgMotionShader), "FG motion diagnostic", nullptr, nullptr,
                           "main", "cs_5_0", 0, 0, &code, &error) : E_NOINTERFACE;
    if (error) {
        utils::logger().warn("[fg] diagnostic shader: {}", static_cast<char const*>(error->GetBufferPointer()));
        error->Release();
    }
    if (SUCCEEDED(hr) && code) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = gRoot;
        pso.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        hr = device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&gPso));
    }
    if (code) code->Release();
    FreeLibrary(compiler);
    if (FAILED(hr) || !gPso) return false;
    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors = 6;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&gHeap)))) return false;
    gIncrement = device->GetDescriptorHandleIncrementSize(heap.Type);
    D3D12_RESOURCE_DESC texture{};
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = width;
    texture.Height = height;
    texture.DepthOrArraySize = texture.MipLevels = 1;
    texture.Format = DXGI_FORMAT_R16G16_FLOAT;
    texture.SampleDesc.Count = 1;
    texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES properties{};
    properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &texture,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&gOutput)))) return false;
    gWidth = width;
    gHeight = height;
    return true;
}

Mode currentMode() {
    if (gMode != Mode::Off && GetTickCount64() >= gDeadline) {
        gMode = Mode::Off;
        gActive.store(false, std::memory_order_release);
        utils::logger().info("[fg] diagnostic: mode=0 reason=timeout");
    }
    return gMode;
}

}

void setMode(Mode value) {
    std::lock_guard lock(gMutex);
    Mode const requested = value <= Mode::Vertical ? value : Mode::Off;
    gMode = requested;
    gDeadline = GetTickCount64() + 30000;
    gLoggedMode = ~0u;
    gActive.store(requested != Mode::Off, std::memory_order_release);
    utils::logger().info("[fg] diagnostic: requested={} durationMs=30000 roi=0,0.6,1,1", static_cast<unsigned>(requested));
}

Mode mode() {
    if (!gActive.load(std::memory_order_acquire)) return Mode::Off;
    std::lock_guard lock(gMutex);
    return currentMode();
}

void* record(void* commandList, void* motion, unsigned width, unsigned height, unsigned slot) {
    if (!gActive.load(std::memory_order_acquire)) return motion;
    std::lock_guard lock(gMutex);
    Mode const active = currentMode();
    if (active == Mode::Off) return motion;
    if (slot >= 3 || !commandList || !motion || !width || !height) {
        gMode = Mode::Off;
        gActive.store(false, std::memory_order_release);
        utils::logger().warn("[fg] diagnostic: invalid input; keeping source MV");
        return motion;
    }
    auto* list = static_cast<ID3D12GraphicsCommandList*>(commandList);
    auto* source = static_cast<ID3D12Resource*>(motion);
    ID3D12Device* device = nullptr;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) {
        gMode = Mode::Off;
        gActive.store(false, std::memory_order_release);
        utils::logger().error("[fg] diagnostic: command list device unavailable; keeping source MV");
        return motion;
    }
    bool const ready = ensure(device, width, height);
    if (!ready) {
        device->Release();
        gMode = Mode::Off;
        gActive.store(false, std::memory_order_release);
        utils::logger().error("[fg] diagnostic: resource creation failed; keeping source MV");
        return motion;
    }
    auto cpu = gHeap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = gHeap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(slot * 2) * gIncrement;
    gpu.ptr += static_cast<UINT64>(slot * 2) * gIncrement;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R16G16_FLOAT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(source, &srv, cpu);
    cpu.ptr += gIncrement;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R16G16_FLOAT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(gOutput, nullptr, &uav, cpu);
    device->Release();
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = gOutput;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = gState;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    list->ResourceBarrier(1, &barrier);
    list->SetDescriptorHeaps(1, &gHeap);
    list->SetComputeRootSignature(gRoot);
    unsigned const params[4] = {width, height, static_cast<unsigned>(active), 0};
    list->SetComputeRoot32BitConstants(0, 4, params, 0);
    list->SetComputeRootDescriptorTable(1, gpu);
    gpu.ptr += gIncrement;
    list->SetComputeRootDescriptorTable(2, gpu);
    list->SetPipelineState(gPso);
    list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    list->ResourceBarrier(1, &barrier);
    gState = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    if (gLoggedMode != static_cast<unsigned>(active)) {
        gLoggedMode = static_cast<unsigned>(active);
        utils::logger().info("[fg] diagnostic: recorded={} source={:#x} output={:#x} size={}x{} slot={} roi=0,0.6,1,1",
            gLoggedMode, reinterpret_cast<std::uintptr_t>(source), reinterpret_cast<std::uintptr_t>(gOutput), width, height, slot);
    }
    return gOutput;
}

void release() {
    std::lock_guard lock(gMutex);
    gMode = Mode::Off;
    gActive.store(false, std::memory_order_release);
    clear();
}

}
