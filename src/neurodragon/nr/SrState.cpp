#include "neurodragon/nr/SrState.h"

namespace neurodragon::nr {

std::atomic<SrOptimalFn> gSrOriginal{nullptr};
std::atomic<unsigned>    gSrCallbackCount{0};

// Forced feature rebuild (Apply with a new model preset). Phase 1 asks the engine
// for a different quality slot, phase 2 restores the mapped one; while either is
// active the sizing callback keeps the render size at the current value, so the
// feature is recreated without moving the resolution (2026-10-24).
std::atomic<unsigned> gSrRebuildPhase{0};
std::atomic<unsigned> gSrRebuildTicks{0};
// Readout hold: after the rebuild phases end the engine can still be using the
// temporary slot for a few frames while it settles, which made the read-only
// section flash. Keep reporting the stable slot until the hold expires.
std::atomic<unsigned> gSrReadoutHold{0};
// Render size captured when the rebuild is requested; the sizing callback pins
// it while the feature is recreated, so the image does not resize.
std::atomic<unsigned> gSrRebuildPinW{0};
std::atomic<unsigned> gSrRebuildPinH{0};
std::atomic<unsigned>    gSrDisplayW{0};
std::atomic<unsigned>    gSrDisplayH{0};
std::atomic<unsigned>    gSrRenderW{0};
std::atomic<unsigned>    gSrRenderH{0};
std::atomic<unsigned>    gSrQuality{0};
std::atomic<unsigned>    gSrSharpBits{0};
std::atomic<unsigned>    gSrDynMinW{0};
std::atomic<unsigned>    gSrDynMinH{0};
std::atomic<unsigned>    gSrDynMaxW{0};
std::atomic<unsigned>    gSrDynMaxH{0};
std::atomic_bool         gSrResetPending{false};

std::atomic<unsigned> gEngineQuality{0};
std::atomic<unsigned> gEngineFlags{0};
std::atomic<unsigned> gEnginePreset{0};
std::atomic<unsigned> gEngineSharpBits{0};

// Telemetry and self-check (docs/K §2.2 ③, docs/I §7). Written from the probe and
// read by the panel; nothing here feeds back into rendering.
std::atomic_bool      gSrFrameCtxHook{false};
std::atomic_bool      gSrFactorTable{false};
std::atomic_bool      gSrCreateSeen{false};
std::atomic<unsigned> gSrEvalCount{0};
std::atomic<unsigned> gSrEvalFailures{0};
std::atomic<unsigned> gSrInputFormat{0};
std::atomic_bool      gSrInputFormatValid{false};
std::atomic<unsigned> gSrJitterXBits{0};
std::atomic<unsigned> gSrJitterYBits{0};

// Engine upscaling configuration (see srDriveFrameContext). Every value is
// measured from the engine's own objects, never inferred.
std::atomic<bool>     gSrEngValid{false};
std::atomic<unsigned> gSrEngCalls{0};
std::atomic<unsigned> gSrEngRejects{0};
std::atomic<unsigned> gSrCtxMode{0};
std::atomic<unsigned> gSrCtxQuality{0};
std::atomic<unsigned> gSrCtxBools{0};
std::atomic<unsigned> gSrCtxFactorBits{0};
std::atomic<unsigned> gSrCtxExtraBits{0};
std::atomic<unsigned> gSrActiveQ{0};
std::atomic<unsigned> gSrRequestedQ{0};
std::atomic<unsigned> gSrActiveFBits{0};
std::atomic<unsigned> gSrRequestedFBits{0};
std::atomic<unsigned> gSrEngRenderW{0};
std::atomic<unsigned> gSrEngRenderH{0};
std::atomic<unsigned> gSrTailFactorBits{0};
// The renderer object the engine hands to the per-frame copy (base+0xdfc53c0).
// Captured on the first call so the per-evaluate request write can target the
// same object without having to re-enter the rebuild path.
std::atomic<void*> gSrEngineObject{nullptr};

#if defined(TEST)
std::atomic<int> gSrLogBudget{200};
#endif

} // namespace neurodragon::nr
