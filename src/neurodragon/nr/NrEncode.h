#pragma once

#include <Windows.h>

#include <d3d12.h>

#include "neurodragon/nr/D3D12Bridge.h"

namespace neurodragon::nr {

// The encode pass: a Reinhard + gamma 2.2 copy of the render rect, because the
// network wants display-referred input while the engine's Color is linear HDR.

// Publish this frame's parameters for the panel's per-frame block (seqlock).
void publishFrameParams(NrFrameParams const& params);

// True when the 1x1 white point exists and this frame already produced a sample.
bool adaptiveExposureOn();

// Smoothing rate for the exposure pass (TRP's rate, clamped against hitches).
float exposureRate();

// One texture sized exactly like the engine's Color (drop-in replacement).
HRESULT createColorSizedTexture(
    ID3D12Device*             device,
    D3D12_RESOURCE_DESC const& colorDesc,
    ID3D12Resource**           out
);

// Builds the encode pipeline state (shader compile included).
bool ensureEncoder(ID3D12Device* device, D3D12_RESOURCE_DESC const& colorDesc);

// Each pass owns its five descriptors: one heap rewritten twice in one frame is a
// race, because the GPU runs both dispatches with the last CPU-writable values.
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
);

// One shader, several jobs: the mode constant selects encode vs Ratio resolve.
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
    float                      skip,
    float                      exposureScale
);

// Shader-visible descriptor table for a pass: slot base -> GPU handle.
D3D12_GPU_DESCRIPTOR_HANDLE gpuTable(int slotBase);

// TRP's Ratio resolve: rebase the network's result onto the original frame and
// point the engine's parameter object at the decoded texture.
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
);

} // namespace neurodragon::nr
