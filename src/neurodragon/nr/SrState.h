#pragma once

#include <atomic>
#include <cstring>

namespace neurodragon::nr {

using SrOptimalFn = int (*)(void*);

// Panel stats carry floats that the render thread publishes through atomics, so the
// bits travel as unsigned and are reinterpreted on the reader's side.
inline unsigned floatBits(float value) {
    unsigned bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

inline float bitsFloat(unsigned bits) {
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

extern std::atomic<SrOptimalFn> gSrOriginal;
extern std::atomic<unsigned>    gSrCallbackCount;

// Forced feature rebuild (Apply with a new model preset). Phase 1 asks the engine
// for a different quality slot, phase 2 restores the mapped one; while either is
// active the sizing callback keeps the render size at the current value, so the
// feature is recreated without moving the resolution (2026-10-24).
extern std::atomic<unsigned> gSrRebuildPhase;
extern std::atomic<unsigned> gSrRebuildTicks;
// Readout hold: after the rebuild phases end the engine can still be using the
// temporary slot for a few frames while it settles, which made the read-only
// section flash. Keep reporting the stable slot until the hold expires.
extern std::atomic<unsigned> gSrReadoutHold;
// Render size captured when the rebuild is requested; the sizing callback pins
// it while the feature is recreated, so the image does not resize.
extern std::atomic<unsigned> gSrRebuildPinW;
extern std::atomic<unsigned> gSrRebuildPinH;
extern std::atomic<unsigned>    gSrDisplayW;
extern std::atomic<unsigned>    gSrDisplayH;
extern std::atomic<unsigned>    gSrRenderW;
extern std::atomic<unsigned>    gSrRenderH;
extern std::atomic<unsigned>    gSrQuality;
extern std::atomic<unsigned>    gSrSharpBits;
extern std::atomic<unsigned>    gSrDynMinW;
extern std::atomic<unsigned>    gSrDynMinH;
extern std::atomic<unsigned>    gSrDynMaxW;
extern std::atomic<unsigned>    gSrDynMaxH;
extern std::atomic_bool         gSrResetPending;

extern std::atomic<unsigned> gEngineQuality;
extern std::atomic<unsigned> gEngineFlags;
extern std::atomic<unsigned> gEnginePreset;
extern std::atomic<unsigned> gEngineSharpBits;

// Telemetry and self-check (docs/K §2.2 ③, docs/I §7). Written from the probe and
// read by the panel; nothing here feeds back into rendering.
extern std::atomic_bool      gSrFrameCtxHook;
extern std::atomic_bool      gSrFactorTable;
extern std::atomic_bool      gSrCreateSeen;
extern std::atomic<unsigned> gSrEvalCount;
extern std::atomic<unsigned> gSrEvalFailures;
extern std::atomic<unsigned> gSrInputFormat;
extern std::atomic_bool      gSrInputFormatValid;
extern std::atomic<unsigned> gSrJitterXBits;
extern std::atomic<unsigned> gSrJitterYBits;

// Engine upscaling configuration (see srDriveFrameContext). Every value is
// measured from the engine's own objects, never inferred.
extern std::atomic<bool>     gSrEngValid;
extern std::atomic<unsigned> gSrEngCalls;
extern std::atomic<unsigned> gSrEngRejects;
extern std::atomic<unsigned> gSrCtxMode;
extern std::atomic<unsigned> gSrCtxQuality;
extern std::atomic<unsigned> gSrCtxBools;
extern std::atomic<unsigned> gSrCtxFactorBits;
extern std::atomic<unsigned> gSrCtxExtraBits;
extern std::atomic<unsigned> gSrActiveQ;
extern std::atomic<unsigned> gSrRequestedQ;
extern std::atomic<unsigned> gSrActiveFBits;
extern std::atomic<unsigned> gSrRequestedFBits;
extern std::atomic<unsigned> gSrEngRenderW;
extern std::atomic<unsigned> gSrEngRenderH;
extern std::atomic<unsigned> gSrTailFactorBits;
// The renderer object the engine hands to the per-frame copy (base+0xdfc53c0).
// Captured on the first call so the per-evaluate request write can target the
// same object without having to re-enter the rebuild path.
extern std::atomic<void*> gSrEngineObject;

#if defined(TEST)
extern std::atomic<int> gSrLogBudget;
#endif


} // namespace neurodragon::nr
