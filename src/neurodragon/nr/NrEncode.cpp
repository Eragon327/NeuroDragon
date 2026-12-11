#include "neurodragon/nr/NrEncode.h"

#include "neurodragon/Config.h"
#include "neurodragon/Log.h"
#include "neurodragon/Test.h"
#include "neurodragon/nr/EncodeShader.h"
#include "neurodragon/nr/NgxApi.h"
#include "neurodragon/nr/NrLog.h"
#include "neurodragon/nr/NrState.h"
#include "neurodragon/probe/VvInject.h"

#include <Windows.h>

#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace neurodragon::nr {


#ifdef TEST
#endif

// Extent the engine's DLSS was last pointed at. TEST-only: its only reader is the
// window-start probe line, which is what tells a window shrink apart from a working
// resize (docs/specs/nr.md §7.6 - the allocation is "grow only").
#ifdef TEST
#endif





void publishFrameParams(NrFrameParams const& params) {
    unsigned const seq = gParamSeq.load(std::memory_order_relaxed);
    gParamSeq.store(seq + 1, std::memory_order_release); // odd = write in progress
    unsigned const target = 1u - gParamCurrent.load(std::memory_order_relaxed);
    gParamSlots[target]   = params;
    gParamCurrent.store(target, std::memory_order_release);
    gParamSeq.store(seq + 2, std::memory_order_release);
}


// There is deliberately no hot reload: config/config.json is imported once at
// load, and the only things that change these values afterwards are the panel's
// "Apply" (in memory) and "Save as default" (memory + file).

constexpr unsigned kNrPassDescriptors = 24;
constexpr unsigned kNrDescriptorFrames = 3;


// Adaptive exposure is usable only when the 1x1 texture exists and the exposure pass
// has already produced a sample in this frame (it runs before the encode/composite).
bool adaptiveExposureOn() {
    return config::get().nr.adaptiveExposure && gExposure != nullptr && gEncodePso != nullptr && gExposureIsSrv;
}

// Smoothing rate for the exposure pass: half of the remaining distance every quarter
// second (TRP's rate), clamped so a long hitch does not snap the white point.
float exposureRate() {
    std::uint64_t const now = GetTickCount64();
    float               dt  = gExposureTick ? static_cast<float>(now - gExposureTick) / 1000.0f : 0.016f;
    gExposureTick           = now;
    dt                      = dt < 0.0f ? 0.0f : (dt > 0.25f ? 0.25f : dt);
    return 1.0f - std::exp2(-dt / 0.25f);
}

using D3DCompileFn =
    HRESULT (*)(LPCVOID, SIZE_T, LPCSTR, void const*, void*, LPCSTR, LPCSTR, UINT, UINT, void**, void**);
using SerializeRootFn = HRESULT (*)(D3D12_ROOT_SIGNATURE_DESC const*, int, void**, void**);

// One texture sized exactly like the engine's Color. The engine's DLSS reads its
// input through a subrect anyway (its own Color is display-sized while the scene
// lives in the top-left render rect), so an identically sized allocation is a
// drop-in replacement at every resolution.
HRESULT createColorSizedTexture(ID3D12Device* device, D3D12_RESOURCE_DESC const& colorDesc, ID3D12Resource** out) {
    D3D12_RESOURCE_DESC desc = colorDesc;
    desc.Flags               = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    desc.MipLevels           = 1;
    desc.DepthOrArraySize    = 1;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    return device->CreateCommittedResource(
        &heap,
        D3D12_HEAP_FLAG_NONE,
        &desc,
        D3D12_RESOURCE_STATE_COMMON,
        nullptr,
        IID_PPV_ARGS(out)
    );
}

// The two HDR<->LDR textures the encode/composite passes need. Separated from the
// pipeline below because NR can be unloaded and created again in one session (the
// feature switch): the PSO, heap and root signature survive an unload, the textures
// do not.
bool ensureEncodeTextures(ID3D12Device* device, D3D12_RESOURCE_DESC const& colorDesc) {
    if (!gEncodedColor && FAILED(createColorSizedTexture(device, colorDesc, &gEncodedColor))) {
        nrLog(1, "[nr] encoded colour allocation failed");
        return false;
    }
    // Route A needs the way back: the NR result is display-referred, engine Color
    // is linear HDR, so the copy-back goes through the inverse of this pass.
    if (!gDecodedColor && FAILED(createColorSizedTexture(device, colorDesc, &gDecodedColor))) {
        nrLog(1, "[nr] decoded colour allocation failed (straight-copy fallback)");
        gDecodedColor = nullptr; // tolerated: Replace falls back to the raw colour
    }
    // 1x1 white point for the adaptive exposure pass (docs/L 3.2). Kept across unloads;
    // the valid flag is what resets, so the next frame snaps instead of smoothing.
    if (!gExposure) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width            = 1;
        desc.Height           = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels        = 1;
        desc.Format           = DXGI_FORMAT_R32_FLOAT;
        desc.SampleDesc       = {1, 0};
        desc.Flags            = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        if (FAILED(device->CreateCommittedResource(
                &heap,
                D3D12_HEAP_FLAG_NONE,
                &desc,
                D3D12_RESOURCE_STATE_COMMON,
                nullptr,
                IID_PPV_ARGS(&gExposure)
            ))) {
            gExposure = nullptr;
            nrLog(1, "[nr] exposure texture allocation failed (adaptive exposure unavailable)");
        } else {
            gExposureIsSrv = false;
            gExposureValid = false;
        }
    }
    return true;
}

bool ensureEncoder(ID3D12Device* device, D3D12_RESOURCE_DESC const& colorDesc) {
    if (gEncodePso) {
        // Pipeline from an earlier load (NR was switched off and on again): only the
        // two textures have to come back.
        return ensureEncodeTextures(device, colorDesc);
    }
    // D3DCompile plus the pipeline state measured 44 ms on 2026-10-23 - below the
    // stage-marker bar, and covered by the enclosing nrCreate pair anyway.
    HMODULE    compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    auto const compile  = compiler ? reinterpret_cast<D3DCompileFn>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    HMODULE    d3d12    = GetModuleHandleW(L"d3d12.dll");
    auto const serialize =
        d3d12 ? reinterpret_cast<SerializeRootFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    if (!compile || !serialize) {
        nrLog(1, "[nr] HDR->LDR encode unavailable (no D3DCompile / SerializeRootSignature)");
        return false;
    }

    void*         code   = nullptr;
    void*         errors = nullptr;
    HRESULT const hr     = compile(
        kEncodeHlsl,
        std::strlen(kEncodeHlsl),
        "nr_encode",
        nullptr,
        nullptr,
        "main",
        "cs_5_1",
        3u /* optimization level 3 */,
        0,
        &code,
        &errors
    );
    if (errors) {
        auto* blob = static_cast<ID3DBlob*>(errors);
        // D3DCompile hands back its diagnostics blob even when it succeeds (warnings),
        // so this must not claim a failure unless the HRESULT actually failed.
        nrLog(
            FAILED(hr) ? 2 : 4, // warnings only: the diagnostic log
            "[nr] encode shader %s: %s",
            FAILED(hr) ? "compile failed" : "compile diagnostics",
            static_cast<char const*>(blob->GetBufferPointer())
        );
        blob->Release();
    }
    if (FAILED(hr) || !code) {
        return false;
    }

    // One descriptor table with five ranges (four SRVs, one UAV) plus the root
    // constants. A multi-table variant failed CreateComputePipelineState with
    // E_INVALIDARG, so everything stays in one table.
    D3D12_DESCRIPTOR_RANGE ranges[6]{};
    for (int i = 0; i < 4; ++i) {
        ranges[i].RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[i].NumDescriptors                    = 1;
        ranges[i].BaseShaderRegister                = static_cast<UINT>(i);
        ranges[i].OffsetInDescriptorsFromTableStart = static_cast<UINT>(i);
    }
    for (int i = 0; i < 2; ++i) {
        ranges[4 + i].RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[4 + i].NumDescriptors                    = 1;
        ranges[4 + i].BaseShaderRegister                = static_cast<UINT>(i);
        ranges[4 + i].OffsetInDescriptorsFromTableStart = static_cast<UINT>(4 + i);
    }

    D3D12_ROOT_PARAMETER parameters[2]{};
    parameters[0].ParameterType    = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable  = {6, ranges};
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    parameters[1].ParameterType    = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[1].Constants        = {0, 0, 16}; // dims, mode, TRP knobs, split compare
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters   = 2;
    rootDesc.pParameters     = parameters;
    rootDesc.Flags           = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    void*         signature  = nullptr;
    void*         rootErrors = nullptr;
    HRESULT const rootHr     = serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &rootErrors);
    if (rootErrors) {
        static_cast<ID3DBlob*>(rootErrors)->Release();
    }
    if (FAILED(rootHr) || !signature) {
        static_cast<ID3DBlob*>(code)->Release();
        nrLog(1, "[nr] encode root signature failed 0x%08X", static_cast<unsigned>(rootHr));
        return false;
    }
    auto*         sigBlob = static_cast<ID3DBlob*>(signature);
    HRESULT const rsHr =
        device
            ->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&gEncodeRoot));
    sigBlob->Release();
    if (FAILED(rsHr)) {
        static_cast<ID3DBlob*>(code)->Release();
        nrLog(1, "[nr] encode CreateRootSignature failed 0x%08X", static_cast<unsigned>(rsHr));
        return false;
    }

    auto*                             codeBlob = static_cast<ID3DBlob*>(code);
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = gEncodeRoot;
    psoDesc.CS             = {codeBlob->GetBufferPointer(), codeBlob->GetBufferSize()};
    HRESULT const psoHr    = device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&gEncodePso));
    if (FAILED(psoHr)) {
        nrLog(1, "[nr] encode PSO failed 0x%08X", static_cast<unsigned>(psoHr));
    } else {
        NR_DEBUG("[nr] encode PSO ok (%llu bytes)", static_cast<unsigned long long>(codeBlob->GetBufferSize()));
    }
    codeBlob->Release();
    if (FAILED(psoHr)) {
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    // Six descriptors per pass: 0-5 exposure, 6-11 encode, 12-17 composite.
    heapDesc.NumDescriptors = kNrPassDescriptors * kNrDescriptorFrames;
    heapDesc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&gEncodeHeap)))) {
        nrLog(1, "[nr] encode descriptor heap failed");
        return false;
    }
    gEncodeStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    if (!ensureEncodeTextures(device, colorDesc)) {
        return false;
    }
    NR_DEBUG("[nr] HDR↔LDR shader 就绪（Reinhard + gamma 2.2 / 反变换）");
    return true;
}

// Binds four SRVs (t0..t3) and one UAV (u0) in the single table. t3 carries the 1x1
// exposure texture (R32_FLOAT) when adaptive exposure is on; the other SRVs are the
// render-sized RGBA16F textures.


// Root constants shared by every dispatch: dims, mode, the (bit-cast) TRP knobs and
// the split-comparison switch. 16 dwords is the whole budget the shader declares;
// the spare fields are for batch 2 (input scaling / quality guards).



// ---- input scaling (docs/L 2.1) -------------------------------------------
// Only the feature's work extent shrinks. The 310.x runtime's reconstruction
// contract does exactly this (TRP's FeatureSession: Color/Output/Backbuffer subrects =
// work extent, MVec/Depth subrects = render extent, MV.Scale unchanged), so the
// guides do not need a downscale pass of their own.

// ---------------------------------------------------------------------------
// Composite: the NR result is rebased onto the original frame (TRP Ratio resolve)
// and the engine's parameter object is pointed at the decoded texture.
// ---------------------------------------------------------------------------
// Route A (docs/D §6.14): make the engine's own upscaler consume the NR result,
// so the picture on screen finally contains NR pixels.
//
// The first attempt () *copied into* the engine's Color and the screen
// went permanently black: Color belongs to the engine's temporal chain, and a
// single near-black frame during world load is never recovered from (all later
// frames read back zero). So nothing engine-owned is written any more. Instead the
// NR result is decoded into our own texture and the engine's *parameter object* is
// pointed at it, right after the engine filled it in and right before it calls
// EvaluateFeature. The engine rewrites Color every frame, so nothing leaks.
//
// NR stays 1:1 at the render resolution (1485x835); the engine's DLSS does the
// real upscaling to 2560x1440.
//
// The composite itself is TRP's Ratio resolve (docs/D §6.16): the network's result
// is rebased onto the original's luminance and its chroma transferred in OkLab, so
// highlights keep coming from the original linear HDR frame instead of the network's
// display-referred output (feeding that output straight to DLSS is what made the
// picture grey and soft). This pass runs after our own evaluate, in the same frame.


void compositeRatio(
    ID3D12GraphicsCommandList* cmd,
    ID3D12Resource*            color,
    D3D12_RESOURCE_STATES      colorState,
    void*                      engineParams,
    void*                      engineOutput,
    unsigned                   renderW,
    unsigned                   renderH,
    unsigned                   featureW,
    unsigned                   featureH
) {
    ID3D12Device* device = nullptr;
    if (FAILED(color->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) || !device) {
        return;
    }
    // Fade the effect in over the first frames of the process, and again after every
    // rebuild. Switching the upscaler's input in one step leaves the previous frame
    // burned into DLSS's history ("第一帧轮廓残留", ); starting at "no change" lets the
    // history converge instead of being overwritten.
    float const ramp = gCompositeRamp >= 24u ? 1.0f : static_cast<float>(gCompositeRamp) / 24.0f;
    if (gCompositeRamp < 24u) {
        ++gCompositeRamp;
    }
    // One composite, two constants: 4 at native size, 6 when the network ran at a
    // smaller extent (docs/L 2.1) - the pass then writes the full-resolution picture
    // from the low-resolution result.
    bool const     scaled         = featureW != renderW || featureH != renderH;
    unsigned const mode           = scaled ? 6u : 4u;
    float const    strengthRamped = config::get().nr.transferStrength * ramp;
    bool const     compare        = config::get().nr.compare != 0;
    bool const     adaptive       = adaptiveExposureOn();
    float          splitFraction  = config::get().nr.compareSplit;
    splitFraction                 = splitFraction < 0.0f ? 0.0f : (splitFraction > 1.0f ? 1.0f : splitFraction);
    setPassConstants(
        cmd,
        renderW,
        renderH,
        mode,
        config::get().nr.whitePoint,
        strengthRamped,
        config::get().nr.colourStrength,
        config::get().nr.maxRatio,
        (compare ? 1u : 0u) | (adaptive ? 2u : 0u),
        splitFraction * static_cast<float>(renderW),
        0.0f,
        0.0f,
        static_cast<float>(featureW),
        static_cast<float>(featureH),
        config::get().nr.broad,
        config::get().nr.detail
    );
    D3D12_RESOURCE_STATES const nrState =
        gNr.outputWasSrv ? D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON;
    auto* nrTex = static_cast<ID3D12Resource*>(gNr.output);

    transition(cmd, color, colorState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(cmd, nrTex, nrState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(
        cmd,
        gDecodedColor,
        gDecodedIsSrv ? D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS
    );
    writeDescriptors(
        device,
        color,
        gEncodedColor,
        nrTex,
        adaptive ? gExposure : nullptr,
        DXGI_FORMAT_R32_FLOAT,
        gDecodedColor,
        DXGI_FORMAT_R16G16B16A16_FLOAT,
        nullptr,
        DXGI_FORMAT_R32_FLOAT,
        12
    );
    device->Release();

    ID3D12DescriptorHeap* heaps[1] = {gEncodeHeap};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetComputeRootSignature(gEncodeRoot);
    cmd->SetPipelineState(gEncodePso);
    cmd->SetComputeRootDescriptorTable(0, gpuTable(12));
    cmd->Dispatch((renderW + 7u) / 8u, (renderH + 7u) / 8u, 1);
    D3D12_RESOURCE_BARRIER uavBarrier{};
    uavBarrier.Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uavBarrier.UAV.pResource = gDecodedColor;
    cmd->ResourceBarrier(1, &uavBarrier);
    transition(cmd, gDecodedColor, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    gDecodedIsSrv = true;
    transition(cmd, color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, colorState);
    transition(cmd, nrTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nrState);

    // Delivery of the composed image (docs/N). Before upscaling the engine's own
    // DLSS consumes it: the parameter object's Color is pointed at our texture right
    // after the engine filled it in and before its EvaluateFeature. After upscaling
    // there is no later consumer to redirect (the upscaler already ran), so the
    // composed image is copied straight back over the engine's Output - the same
    // ALL -> COPY_DEST -> ALL round trip RCAS already proves on that resource.
    if (gNr.placement == 1) {
        auto* target = static_cast<ID3D12Resource*>(engineOutput);
        if (target) {
            // CopyTextureRegion, not CopyResource: gDecodedColor is allocated for the
            // largest domain ever seen ("grow only"), so after a window shrink it can
            // be larger than the current Output. CopyResource requires identical
            // dimensions and would be an invalid call every frame.
            D3D12_RESOURCE_DESC const targetDesc = target->GetDesc();
            UINT const width  = gNr.domainWidth < targetDesc.Width ? gNr.domainWidth : static_cast<UINT>(targetDesc.Width);
            UINT const height = gNr.domainHeight < targetDesc.Height ? gNr.domainHeight : static_cast<UINT>(targetDesc.Height);
            if (width && height) {
                transition(cmd, target, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                transition(
                    cmd,
                    gDecodedColor,
                    D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_COPY_SOURCE
                );
                D3D12_TEXTURE_COPY_LOCATION dst{};
                dst.pResource        = target;
                dst.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dst.SubresourceIndex = 0;
                D3D12_TEXTURE_COPY_LOCATION src{};
                src.pResource        = gDecodedColor;
                src.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                src.SubresourceIndex = 0;
                D3D12_BOX box{};
                box.left   = 0;
                box.top    = 0;
                box.front  = 0;
                box.right  = width;
                box.bottom = height;
                box.back   = 1;
                cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                transition(cmd, target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
                transition(
                    cmd,
                    gDecodedColor,
                    D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE
                );
            }
        }
    } else {
        paramSetPtr(engineParams, "Color", gDecodedColor);
        gSwapParams   = engineParams;
        gColorSwapped = true;
#ifdef TEST
        if (gDecodedColor) {
            D3D12_RESOURCE_DESC const fedDesc = gDecodedColor->GetDesc();
            gFedWidth  = static_cast<unsigned>(fedDesc.Width);
            gFedHeight = static_cast<unsigned>(fedDesc.Height);
            gFedFormat = static_cast<unsigned>(fedDesc.Format);
        }
#endif
    }
#ifdef TEST
    gFedResource = gDecodedColor;
    gFedDomain = 0;
#endif
#ifdef TEST
    static bool logged = false;
    if (!logged) {
        logged = true;
        NR_DEBUG(
            "[nr] Replace=6 placement=%s 生效：TRP Ratio 合成（strength=%.2f white=%.2f colour=%.2f maxRatio=%.2f）",
            gNr.placement == 1 ? "after" : "before",
            static_cast<double>(strengthRamped),
            static_cast<double>(config::get().nr.whitePoint),
            static_cast<double>(config::get().nr.colourStrength),
            static_cast<double>(config::get().nr.maxRatio)
        );
    }
#endif
}

void writeDescriptors(
    ID3D12Device*   device,
    ID3D12Resource* s0,
    ID3D12Resource* s1,
    ID3D12Resource* s2,
    ID3D12Resource* s3,
    DXGI_FORMAT     s3Format,
    ID3D12Resource* target,
    DXGI_FORMAT     targetFormat,
    ID3D12Resource* target1,
    DXGI_FORMAT     target1Format,
    int             slotBase
) {
    // Each pass gets its OWN five descriptors: a single heap rewritten twice in one
    // frame is a race - the GPU executes both dispatches with the descriptors the
    // CPU wrote LAST, so the encode pass silently wrote into the composite's target
    // and gEncodedColor never got refreshed after the first frame.
    D3D12_CPU_DESCRIPTOR_HANDLE handle  = gEncodeHeap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr                         += static_cast<SIZE_T>(slotBase + kNrPassDescriptors * probe::vv::inject::descriptorSlot()) * gEncodeStride;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension                = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping      = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels          = 1;
    ID3D12Resource* const sources[3] = {s0, s1, s2};
    for (int i = 0; i < 3; ++i) {
        if (sources[i]) {
            srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            device->CreateShaderResourceView(sources[i], &srv, handle);
        }
        handle.ptr += gEncodeStride;
    }
    if (s3) {
        srv.Format = s3Format;
        device->CreateShaderResourceView(s3, &srv, handle);
    }
    handle.ptr += gEncodeStride;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format        = targetFormat;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(target, nullptr, &uav, handle);
    handle.ptr += gEncodeStride;
    if (target1) {
        uav.Format = target1Format;
        device->CreateUnorderedAccessView(target1, nullptr, &uav, handle);
    }
}

void setPassConstants(
    ID3D12GraphicsCommandList* cmd,
    unsigned                   w,
    unsigned                   h,
    unsigned                   mode,
    float                      whitePoint,
    float                      transferStrength,
    float                      colourStrength,
    float                      maxRatio,
    unsigned                   flags,
    float                      splitX,
    float                      srcW,
    float                      srcH,
    float                      lowW,
    float                      lowH,
    float                      broad,
    float                      detail
) {
    auto bits = [](float f) {
        std::uint32_t out = 0;
        std::memcpy(&out, &f, sizeof(out));
        return out;
    };
    std::uint32_t const v[16] = {
        w,
        h,
        mode,
        bits(whitePoint),
        bits(transferStrength),
        bits(colourStrength),
        bits(maxRatio),
        flags,
        bits(splitX),
        bits(srcW),
        bits(srcH),
        bits(lowW),
        bits(lowH),
        bits(broad),
        bits(detail),
        0u
    };
    cmd->SetComputeRoot32BitConstants(1, 16, v, 0);
}

D3D12_GPU_DESCRIPTOR_HANDLE gpuTable(int slotBase) {
    D3D12_GPU_DESCRIPTOR_HANDLE handle  = gEncodeHeap->GetGPUDescriptorHandleForHeapStart();
    handle.ptr                         += static_cast<UINT64>(slotBase + kNrPassDescriptors * probe::vv::inject::descriptorSlot()) * gEncodeStride;
    return handle;
}


} // namespace neurodragon::nr
