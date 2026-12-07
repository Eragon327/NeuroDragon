#include "neurodragon/nr/D3D12Bridge.h"

#include "neurodragon/Config.h"
#include "neurodragon/Log.h"
#include "neurodragon/Test.h"
#include "neurodragon/nr/NgxApi.h"
#include "neurodragon/nr/NrLog.h"
#include "neurodragon/nr/NrStamps.h"
#include "neurodragon/nr/SrState.h"

#include <Windows.h>

#include <d3d12.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace neurodragon::nr {

// ---------------------------------------------------------------------------
// Engine SR (DLSS feature 1): a read-only view of the engine's own upscaling.
//
// The engine sizes its render targets by calling the callback stored under
// "DLSSOptimalSettingsCallback" (docs/I §10.3). Wrapping that pointer is the
// cheapest observation point - and, later, the lever for an arbitrary R_in.
// The wrapper below forwards the answer unchanged: it records it, and in a TEST
// build logs it. No value is modified, so the picture cannot change.
// ---------------------------------------------------------------------------
namespace {


int srOptimalCallback(void* params) {
    SrOptimalFn const original = gSrOriginal.load(std::memory_order_relaxed);
    int const         ret      = original ? original(params) : 0;
    if (!params) {
        return ret;
    }
    unsigned const displayW = paramGetU32(params, "Width");
    unsigned const displayH = paramGetU32(params, "Height");
    unsigned const quality  = paramGetU32(params, "PerfQualityValue");
    unsigned       renderW  = paramGetU32(params, "OutWidth");
    unsigned       renderH  = paramGetU32(params, "OutHeight");
    unsigned const minW     = paramGetU32(params, "DLSS.Get.Dynamic.Min.Render.Width");
    unsigned const minH     = paramGetU32(params, "DLSS.Get.Dynamic.Min.Render.Height");
    unsigned const maxW     = paramGetU32(params, "DLSS.Get.Dynamic.Max.Render.Width");
    unsigned const maxH     = paramGetU32(params, "DLSS.Get.Dynamic.Max.Render.Height");
    float const    sharp    = paramGetF32(params, "Sharpness");

    // Forced rebuild: while one is in flight the engine is asked for a different
    // quality slot, so pin the size (and the dynamic range) to the size captured
    // at request time. Otherwise the temporary slot's range clamps it (q=3 pins
    // 853, q=5 clamps to 2534; 2026-10-24).
    if (gSrRebuildPhase.load(std::memory_order_relaxed) != 0) {
        unsigned const pinW = gSrRebuildPinW.load(std::memory_order_relaxed);
        unsigned const pinH = gSrRebuildPinH.load(std::memory_order_relaxed);
        if (pinW != 0 && pinH != 0) {
            paramSetU32(params, "DLSS.Get.Dynamic.Min.Render.Width", pinW);
            paramSetU32(params, "DLSS.Get.Dynamic.Min.Render.Height", pinH);
            paramSetU32(params, "DLSS.Get.Dynamic.Max.Render.Width", pinW);
            paramSetU32(params, "DLSS.Get.Dynamic.Max.Render.Height", pinH);
            paramSetU32(params, "OutWidth", pinW);
            paramSetU32(params, "OutHeight", pinH);
            renderW = pinW;
            renderH = pinH;
#if defined(TEST)
            nrLog(0, "[sr] rebuild size pinned to %ux%u", pinW, pinH);
#endif
        }
    }

    unsigned const n = gSrCallbackCount.fetch_add(1, std::memory_order_relaxed) + 1;
    gSrDisplayW.store(displayW, std::memory_order_relaxed);
    gSrDisplayH.store(displayH, std::memory_order_relaxed);
    gSrRenderW.store(renderW, std::memory_order_relaxed);
    gSrRenderH.store(renderH, std::memory_order_relaxed);
    gSrQuality.store(quality, std::memory_order_relaxed);
    gSrSharpBits.store(floatBits(sharp), std::memory_order_relaxed);
    gSrDynMinW.store(minW, std::memory_order_relaxed);
    gSrDynMinH.store(minH, std::memory_order_relaxed);
    gSrDynMaxW.store(maxW, std::memory_order_relaxed);
    gSrDynMaxH.store(maxH, std::memory_order_relaxed);

#if defined(TEST)
    if (gSrLogBudget.fetch_sub(1, std::memory_order_relaxed) > 0) {
        // Who calls the engine's sizing function? The backtrace answers it without
        // hooking an unknown-signature function.
        void*          frames[6]{};
        USHORT const   depth   = ::CaptureStackBackTrace(2, 6, frames, nullptr);
        std::uintptr_t exeBase = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
        char           stack[256]{};
        int            used = 0;
        for (USHORT i = 0; i < depth && used < 200; ++i) {
            used += std::snprintf(
                stack + used,
                sizeof(stack) - static_cast<std::size_t>(used),
                " exe+%llx",
                static_cast<unsigned long long>(
                    reinterpret_cast<std::uintptr_t>(frames[i]) - exeBase
                )
            );
        }
        nrLog(0, "[sr] cb stack:%s", stack);
        nrLog(
            0,
            "[sr] cb #%u display=%ux%u q=%u -> render=%ux%u sharp=%.3f dyn[%ux%u..%ux%u] ret=0x%08X",
            n,
            displayW,
            displayH,
            quality,
            renderW,
            renderH,
            static_cast<double>(sharp),
            minW,
            minH,
            maxW,
            maxH,
            static_cast<unsigned>(ret)
        );
    }
#else
    (void)n;
#endif
    return ret;
}

} // namespace

float srFactorForPercent(int percent) {
    switch (percent) {
    case 33:
        return 0.3333f; // matches the engine's 853x480 at 2560x1440
    case 50:
        return 0.5f;
    case 58:
        return 0.58f;
    case 66:
        return 0.6667f; // matches the engine's 1707x960
    case 100:
        return 1.0f;
    default:
        return 0.0f;
    }
}

int srQualityForPercent(int percent) {
    switch (percent) {
    case 33:
        return 3; // UltraPerformance
    case 50:
        return 0; // Performance
    case 58:
        return 1; // Balanced
    case 66:
        return 2; // Quality
    case 100:
        return 5; // DLAA
    default:
        return -1;
    }
}

// The engine's CreateFeature parameter object is the last place the DLSS model
// preset can be set. TRP wrote all six per-quality hints the same way; the engine
// marks the value with 0x80000000, so that bit is preserved. 0 is written too:
// the object is reused across feature builds, so skipping it would leave a
// previously chosen preset in place instead of returning to the driver default.
void srApplyCreateOverrides(void* params, int feature) {
    if (!params || feature != 1) { // 1 = NVSDK_NGX_Feature_SuperSampling (DLSS)
        return;
    }
    gSrCreateSeen.store(true, std::memory_order_relaxed);
    static char const* const keys[] = {
        "DLSS.Hint.Render.Preset.DLAA",
        "DLSS.Hint.Render.Preset.Quality",
        "DLSS.Hint.Render.Preset.Balanced",
        "DLSS.Hint.Render.Preset.Performance",
        "DLSS.Hint.Render.Preset.UltraPerformance",
        "DLSS.Hint.Render.Preset.UltraQuality",
    };
    unsigned const preset = static_cast<unsigned>(config::get().sr.preset);
    unsigned const old    = paramGetU32(params, "DLSS.Hint.Render.Preset.Quality");
    for (char const* key : keys) {
        unsigned const current = paramGetU32(params, key);
        paramSetU32(params, key, (current & 0x80000000u) | preset);
    }
#if defined(TEST)
    nrLog(0, "[sr] create preset=%u (hint 0x%x -> 0x%x)", preset, old, (old & 0x80000000u) | preset);
#endif
}

void srInstallCallback(void* params) {
    if (!params) {
        return;
    }
    void* current = paramGetResource(params, "DLSSOptimalSettingsCallback");
    if (!current || current == reinterpret_cast<void*>(&srOptimalCallback)) {
        return;
    }
    // The first pointer seen is the runtime's own function (nvngx_dlss.dll). Any
    // later object carries either the same one or our wrapper, which is skipped
    // above; the saved copy is the only callable original.
    SrOptimalFn expected = nullptr;
    (void)gSrOriginal.compare_exchange_strong(expected, reinterpret_cast<SrOptimalFn>(current));
    paramSetPtr(params, "DLSSOptimalSettingsCallback", reinterpret_cast<void*>(&srOptimalCallback));
    NR_DEBUG("[sr] wrapped optimal-settings callback params=%p orig=%p", params, current);
}

void srReadEngineParams(void* params) {
    if (!params) {
        return;
    }
    gEngineQuality.store(paramGetU32(params, "PerfQualityValue"), std::memory_order_relaxed);
    gEngineFlags.store(paramGetU32(params, "DLSS.Feature.Create.Flags"), std::memory_order_relaxed);
    gEnginePreset.store(paramGetU32(params, "DLSS.Hint.Render.Preset.Quality"), std::memory_order_relaxed);
    gEngineSharpBits.store(floatBits(paramGetF32(params, "Sharpness")), std::memory_order_relaxed);
    // Jitter the engine is feeding this frame (docs/K §2.2 ③ telemetry): the panel
    // could only show it in a TEST build before, because reading it needed the
    // parameter setters; reading what the engine wrote does not.
    gSrJitterXBits.store(floatBits(paramGetF32(params, "Jitter.Offset.X")), std::memory_order_relaxed);
    gSrJitterYBits.store(floatBits(paramGetF32(params, "Jitter.Offset.Y")), std::memory_order_relaxed);
    // Input format of the engine's own Color texture. Read-only: the parameter object
    // hands out the resource, so its desc is the only place the format appears.
    if (auto* color = static_cast<ID3D12Resource*>(paramGetResource(params, "Color"))) {
        auto const desc = color->GetDesc();
        if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            gSrInputFormat.store(static_cast<unsigned>(desc.Format), std::memory_order_relaxed);
            gSrInputFormatValid.store(true, std::memory_order_relaxed);
        }
    }

    // One-shot history wipe. The engine never clears this key itself, so leaving
    // it at 1 would reset every frame; writing 0 again on the next frame restores
    // the engine's own "no reset" state.
    static bool restoreReset = false;
    if (gSrResetPending.exchange(false, std::memory_order_relaxed)) {
        paramSetI32(params, "Reset", 1);
        restoreReset = true;
        NR_DEBUG("[sr] manual reset: Reset=1 for one frame");
    } else if (restoreReset) {
        restoreReset = false;
        paramSetI32(params, "Reset", 0);
    }
}

void srRequestReset() { gSrResetPending.store(true, std::memory_order_relaxed); }

void srSetFrameContextHook(bool ok) { gSrFrameCtxHook.store(ok, std::memory_order_relaxed); }

void srSetFactorTable(bool ok) { gSrFactorTable.store(ok, std::memory_order_relaxed); }

void srReportEvaluation(int result) {
    gSrEvalCount.fetch_add(1, std::memory_order_relaxed);
    if (result != 1) {
        gSrEvalFailures.fetch_add(1, std::memory_order_relaxed);
    }
}


} // namespace neurodragon::nr
