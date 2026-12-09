#pragma once

#include <Windows.h>

#include <d3d12.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "neurodragon/nr/D3D12Bridge.h"
#include "neurodragon/nr/NgxApi.h"

namespace neurodragon::nr {

// NR feature bookkeeping. Lifted verbatim out of D3D12Bridge.cpp so the encode,
// record and lifecycle units share it (ADR 0006: state first, then functions).

struct NrState {
    void*             params   = nullptr;
    void*             feature  = nullptr;
    CreateFeatureFn   create   = nullptr;
    EvaluateFeatureFn evaluate = nullptr;
    ReleaseFeatureFn  release  = nullptr;
    ID3D12Resource*   output   = nullptr;
    // The feature's work extent. Smaller than the domain when input scaling is on
    // (docs/L 2.1): Width/Height, Color/Output/Backbuffer subrects and the encode
    // dispatch all use this size, the composite uses `domain*`.
    unsigned          width    = 0;
    unsigned          height   = 0;
    // The extent NR actually processes (docs/N): the render size before upscaling
    // (Color's scene subrect) and the engine Output size after it. Guide extents
    // (Depth/MVec) stay `renderWidth/Height` in both placements.
    unsigned          domainWidth  = 0;
    unsigned          domainHeight = 0;
    // The engine's render size (what the probe passes in every frame) = guide size.
    unsigned          renderWidth  = 0;
    unsigned          renderHeight = 0;
    // Placement axis (docs/N): 0 = before the upscaler, 1 = after it. `-1` until
    // the first creation. A refused after create sets `afterFallback` for the
    // session; the effective side is then 0 again.
    int               placement     = -1;
    bool              afterFallback = false;
    // The placement/extent that already failed once, so a refused combination is
    // not retried every frame.
    int               failedPlacement = -1;
    // A scaled create failed once: stay at 100% for this session instead of asking
    // the runtime again every time the size moves. Cleared when the user picks a
    // different percentage, so choosing another value retries.
    bool              scaleDisabled = false;
    int               failedPercent = 100; // the percentage that failed, so another one retries
    // Allocation size of output/encoded/decoded. Grow-only: a smaller render size
    // only narrows the subrects, so reallocating on every downscale would burn VRAM
    // for nothing.
    unsigned texWidth                 = 0;
    unsigned texHeight                = 0;
    unsigned rebuilds                 = 0; // resolution changes followed
    unsigned lastRebuildEval          = 0; // evalCount when the last one ran
    unsigned failuresAtRebuild        = 0; // evalFailures when the last one ran
    bool     rebuildLimitLogged       = false;
    unsigned failedWidth              = 0; // new size that failed once
    unsigned failedHeight             = 0;
    bool     created                  = false;
    bool     attempted                = false;
    bool     outputWasSrv             = false;
    bool     shutdown                 = false;
    bool     resourceRoundtripChecked = false;
    unsigned evalCount                = 0;
    unsigned evalFailures             = 0; // telemetry (docs/L 3.3): failed evaluations
    int      lastError                = 0;
    // The engine's own DLSS output (the texture the panel calls "Output"). Purely
    // for display; 0 until the first frame that handed us one.
    unsigned engineOutputWidth  = 0;
    unsigned engineOutputHeight = 0;
};

// What the engine's own DLSS is doing this frame, independent of NR. The panel's
// monitor reads it, so switching NR off does not blank out the sizes.
struct EngineFrame {
    unsigned renderWidth  = 0;
    unsigned renderHeight = 0;
    unsigned outputWidth  = 0;
    unsigned outputHeight = 0;
    void*    output       = nullptr;
};

// Engine NGX identity, captured from the engine's own NVSDK_NGX_D3D12_Init* call
// (see probe/RenderProbe.cpp) and reused when we initialise the runtime ourselves.
extern unsigned long long gEngineAppId;
extern std::wstring       gEngineDataPath;

// --- render-thread state ----------------------------------------------------

extern int gWindowIndex ;
#ifdef TEST
extern void* gFedResource ;
#endif
#ifdef TEST
extern int   gFedDomain   ; // 0 = linear HDR, 1 = display-encoded
#endif
#ifdef TEST
extern unsigned gFedWidth  ;
#endif
#ifdef TEST
extern unsigned gFedHeight ;
#endif
#ifdef TEST
extern unsigned gFedFormat ;
#endif
extern std::atomic<bool> gBypass;
extern std::atomic_bool gEngineResetPending;
extern void* gEngineColor  ;
extern void* gSwapParams   ;
extern bool  gColorSwapped ;
extern bool  gColorEchoLogged ; // one-shot probe: engine handed our own texture back
extern std::atomic_bool gResetRequested;
extern NrFrameParams         gParamSlots[2];
extern std::atomic<unsigned> gParamCurrent;
extern std::atomic<unsigned> gParamSeq;
extern ID3D12RootSignature* gEncodeRoot ;
extern ID3D12PipelineState*  gEncodePso    ;
extern ID3D12DescriptorHeap* gEncodeHeap   ;
extern ID3D12Resource*       gEncodedColor ;
extern ID3D12Resource*       gDecodedColor ;
extern ID3D12Resource* gExposure      ;
extern bool            gExposureIsSrv ;
extern bool            gExposureValid ;
extern std::uint64_t   gExposureTick  ;
extern UINT gEncodeStride ;
extern bool gEncodedIsSrv ;
extern bool gDecodedIsSrv ;
extern NrState gNr;
extern EngineFrame gEngineFrame;
extern void*                        gGameQueue ;
extern std::vector<void*>           gRetiredFeatures;
extern std::vector<ID3D12Resource*> gRetiredResources;
extern unsigned gCompositeRamp ;
extern std::atomic_bool gUnloadRequested;

} // namespace neurodragon::nr
