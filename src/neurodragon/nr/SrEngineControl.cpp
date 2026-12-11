#include "neurodragon/nr/D3D12Bridge.h"

#include "neurodragon/Config.h"
#include "neurodragon/Log.h"
#include "neurodragon/Test.h"
#include "neurodragon/nr/NgxApi.h"
#include "neurodragon/nr/NrLog.h"
#include "neurodragon/nr/SrState.h"

#include <Windows.h>

#include <d3d12.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace neurodragon::nr {

// ---------------------------------------------------------------------------
// Engine upscaling configuration: measured, and optionally overridden.
//
// The engine copies the frame's upscaling parameters into the renderer once per
// frame (base+0xdfc53c0). The context layout is:
//   +0xe806d8 mode (int)   +0xe806dc quality (int)
//   +0xe806e0 flags (2+2 bytes)   +0xe806e4 factor (float)
//   +0xe8083c second factor (float)
// and the renderer mirrors them at +0x3c56424..30, with the render size at
// +0x3c56434/38. The quality slot is what the engine feeds both into the
// optimal-settings callback and into its own world render rect, so it is the
// only lever that can move the world above the 58% Balanced factor (docs/I §11).
//
// Writes happen only when config.sr.qualityOverride / factorOverride are set;
// with both 0 this function is a pure read-out.
// ---------------------------------------------------------------------------
namespace {

constexpr std::size_t kCtxMode      = 0xe806d8;
constexpr std::size_t kCtxQuality   = 0xe806dc;
constexpr std::size_t kCtxFlags     = 0xe806e0;
constexpr std::size_t kCtxFactor    = 0xe806e4;
constexpr std::size_t kCtxExtra     = 0xe8083c;

constexpr std::size_t kEngActiveQ   = 0x3c56418;
constexpr std::size_t kEngActiveF   = 0x3c56420;
constexpr std::size_t kEngRequestQ  = 0x3c56428;
constexpr std::size_t kEngRequestF  = 0x3c56430;
constexpr std::size_t kEngRenderW   = 0x3c56434;
constexpr std::size_t kEngRenderH   = 0x3c56438;
constexpr std::size_t kEngTailF     = 0x3c5644c;

unsigned loadU32(void* base, std::size_t offset) {
    unsigned value = 0;
    std::memcpy(&value, static_cast<std::uint8_t*>(base) + offset, sizeof(value));
    return value;
}

float loadF32(void* base, std::size_t offset) {
    float value = 0.0f;
    std::memcpy(&value, static_cast<std::uint8_t*>(base) + offset, sizeof(value));
    return value;
}

void storeU32(void* base, std::size_t offset, unsigned value) {
    std::memcpy(static_cast<std::uint8_t*>(base) + offset, &value, sizeof(value));
}

void storeF32(void* base, std::size_t offset, float value) {
    std::memcpy(static_cast<std::uint8_t*>(base) + offset, &value, sizeof(value));
}

// The engine uses -1 as the "no explicit override / Automatic" sentinel for
// these factors, so the check has to accept it: rejecting -1 made the first
// version skip every call, including the world load (2026-10-23 log).
bool plausibleFactor(float value) { return value > -2.0f && value < 4.0f; }

// The slot the engine should use for the chosen percentage. Every offered ratio
// now has its own native DLSS slot (33/50/58/66/100 -> 3/0/1/2/5), so this is a
// pure mapping: no slot has to be borrowed and no forced rebuild is needed. Both
// writers (the per-frame context copy and the per-evaluate request) use it.
unsigned chosenQuality() {
    int const pct = config::get().sr.scalePercent;
    if (pct <= 0) {
        return 0xFFFFFFFFu;
    }
    int const mapped = srQualityForPercent(pct);
    return mapped < 0 ? 0xFFFFFFFFu : static_cast<unsigned>(mapped);
}

// Quality to write during the current frame: a forced rebuild asks for a
// different slot in phase 1 and the mapped one in phase 2. The ctx writer is the
// one that reaches the frame builder; the per-evaluate writer only mirrors it.
unsigned currentQuality(unsigned wantedQ) {
    unsigned const phase = gSrRebuildPhase.load(std::memory_order_relaxed);
    if (phase == 0) {
        return wantedQ;
    }
    return (phase == 1) ? ((wantedQ == 2u) ? 1u : 2u) : wantedQ;
}

} // namespace

void srDriveFrameContext(void* engine, void* ctx) {
    if (!engine || !ctx) {
        return;
    }
    unsigned const calls = gSrEngCalls.fetch_add(1, std::memory_order_relaxed) + 1;

    unsigned const ctxMode    = loadU32(ctx, kCtxMode);
    unsigned const ctxQuality = loadU32(ctx, kCtxQuality);
    unsigned const ctxFlags   = loadU32(ctx, kCtxFlags);
    float const    ctxFactor  = loadF32(ctx, kCtxFactor);
    float const    ctxExtra   = loadF32(ctx, kCtxExtra);

    unsigned const activeQ    = loadU32(engine, kEngActiveQ);
    unsigned const requestedQ = loadU32(engine, kEngRequestQ);
    unsigned const renderW    = loadU32(engine, kEngRenderW);
    unsigned const renderH    = loadU32(engine, kEngRenderH);
    float const    activeF    = loadF32(engine, kEngActiveF);
    float const    requestedF = loadF32(engine, kEngRequestF);
    float const    tailF      = loadF32(engine, kEngTailF);

    // Sanity gate: only the fields this hook writes (quality) and reads for the
    // decision (active factor) have to look like the layout it was built
    // against. The rest is published, not trusted: rejecting on them made the
    // first version silently do nothing (2026-10-23).
    bool const valid = ctxMode <= 8 && ctxQuality <= 8 && activeQ <= 8 && plausibleFactor(activeF) && renderW <= 16384
                    && renderH <= 16384;

    gSrEngValid.store(valid, std::memory_order_relaxed);
    gSrEngineObject.store(engine, std::memory_order_relaxed);
    if (calls <= 10) {
        nrLog(
            4,
            "[sr] ctx call #%u engine=%p ctx=%p mode=%u q=%u flags=0x%x f=%.3f extra=%.3f | aq=%u rq=%u af=%.3f "
            "rf=%.3f render=%ux%u tail=%.3f valid=%d",
            calls,
            engine,
            ctx,
            ctxMode,
            ctxQuality,
            ctxFlags,
            static_cast<double>(ctxFactor),
            static_cast<double>(ctxExtra),
            activeQ,
            requestedQ,
            static_cast<double>(activeF),
            static_cast<double>(requestedF),
            renderW,
            renderH,
            static_cast<double>(tailF),
            valid ? 1 : 0
        );
    }
    if (!valid) {
        if (gSrEngRejects.fetch_add(1, std::memory_order_relaxed) < 3) {
            nrLog(
                0,
                "[sr] ctx layout rejected (mode=%u q=%u aq=%u rq=%u f=%.3f af=%.3f rf=%.3f tail=%.3f rw=%u rh=%u)",
                ctxMode,
                ctxQuality,
                activeQ,
                requestedQ,
                static_cast<double>(ctxFactor),
                static_cast<double>(activeF),
                static_cast<double>(requestedF),
                static_cast<double>(tailF),
                renderW,
                renderH
            );
        }
        return;
    }


    // Only touch the quality slot once the engine has already created its DLSS
    // feature (the callback wrapper is installed by CreateFeature). Writing a
    // non-default q before that makes the engine skip DLSS entirely - observed
    // 2026-10-23: config q=5 at startup -> no CreateFeature, no EvaluateFeature,
    // so NR never ran. After creation the same write is what drives the rebuild.
    bool const engineHasDlss = gSrOriginal.load(std::memory_order_relaxed) != nullptr;

    // A rebuild requested before the engine has a DLSS feature (panel opened at the
    // main menu, ray tracing off) has nothing to rebuild: the phase machine could
    // only advance inside the canWrite branch below, so it would stay armed for the
    // rest of the session and the panel would read "rebuilding" forever. Drop the
    // request instead - the next CreateFeature reads our overrides anyway (docs/J §6).
    if (!engineHasDlss && gSrRebuildPhase.load(std::memory_order_relaxed) != 0) {
        gSrRebuildPhase.store(0, std::memory_order_relaxed);
        gSrRebuildTicks.store(0, std::memory_order_relaxed);
        gSrReadoutHold.store(0, std::memory_order_relaxed);
        NR_DEBUG("[sr] rebuild request dropped: the engine has no DLSS feature yet");
    }

    unsigned newQuality = ctxQuality;
    unsigned const wantedQ = chosenQuality();
    unsigned const phase   = gSrRebuildPhase.load(std::memory_order_relaxed);
    bool const     holdReadout = phase != 0 || gSrReadoutHold.load(std::memory_order_relaxed) != 0;
    // A forced rebuild also has to work while "follow the engine" is selected:
    // there is no mapped slot then, so the engine's own ctx quality is the base.
    unsigned const baseQ   = (wantedQ != 0xFFFFFFFFu) ? wantedQ : ctxQuality;
    bool const     canWrite = engineHasDlss && (wantedQ != 0xFFFFFFFFu || phase != 0);
    if (canWrite) {
        newQuality = currentQuality(baseQ);
        // Advance the forced-rebuild state machine here: this hook runs once per
        // frame and its ctx write is what the shim copies into the renderer; the
        // per-evaluate writer must not advance it a second time.
        if (phase != 0) {
            unsigned const ticks = gSrRebuildTicks.fetch_add(1, std::memory_order_relaxed) + 1;
            if (phase == 1) {
                if (ticks >= 6) {
                    gSrRebuildPhase.store(2, std::memory_order_relaxed);
                    gSrRebuildTicks.store(0, std::memory_order_relaxed);
                }
            } else if (ticks >= 6) {
                gSrRebuildPhase.store(0, std::memory_order_relaxed);
            }
        }
        if (newQuality != ctxQuality) {
            storeU32(ctx, kCtxQuality, newQuality);
        }
    }

    // The engine really is using the temporary slot for a few frames; report the
    // stable one so the read-only section does not flash another slot. The size
    // and the model are unchanged, only the slot used to force the recreate.
    unsigned const readoutQ = (holdReadout && canWrite) ? baseQ : newQuality;
    if (gSrReadoutHold.load(std::memory_order_relaxed) != 0) {
        gSrReadoutHold.fetch_sub(1, std::memory_order_relaxed);
    }

#if defined(TEST)
    if (newQuality != ctxQuality) {
        static std::uint64_t lastLog = 0;
        auto const          now     = GetTickCount64();
        if (now - lastLog > 1000) {
            lastLog = now;
            nrLog(
                0,
                "[sr] ctx write q=%u->%u (engine aq=%u af=%.3f render=%ux%u)",
                ctxQuality,
                newQuality,
                activeQ,
                static_cast<double>(activeF),
                renderW,
                renderH
            );
        }
    }
    if (calls <= 5 || calls % 600 == 0) {
        nrLog(
            0,
            "[sr] ctx #%u q=%u f=%.3f extra=%.3f flags=0x%x | engine aq=%u rq=%u af=%.3f rf=%.3f render=%ux%u tail=%.3f",
            calls,
            newQuality,
            static_cast<double>(ctxFactor),
            static_cast<double>(ctxExtra),
            ctxFlags,
            activeQ,
            requestedQ,
            static_cast<double>(activeF),
            static_cast<double>(requestedF),
            renderW,
            renderH,
            static_cast<double>(tailF)
        );
    }
#else
    (void)calls;
    (void)ctxFlags;
    (void)ctxExtra;
#endif

    gSrCtxMode.store(ctxMode, std::memory_order_relaxed);
    gSrCtxQuality.store(readoutQ, std::memory_order_relaxed);
    gSrCtxBools.store(ctxFlags, std::memory_order_relaxed);
    gSrCtxFactorBits.store(floatBits(ctxFactor), std::memory_order_relaxed);
    gSrCtxExtraBits.store(floatBits(ctxExtra), std::memory_order_relaxed);
    gSrActiveQ.store(holdReadout ? baseQ : activeQ, std::memory_order_relaxed);
    gSrRequestedQ.store(holdReadout ? baseQ : requestedQ, std::memory_order_relaxed);
    gSrActiveFBits.store(floatBits(activeF), std::memory_order_relaxed);
    gSrRequestedFBits.store(floatBits(requestedF), std::memory_order_relaxed);
    gSrEngRenderW.store(renderW, std::memory_order_relaxed);
    gSrEngRenderH.store(renderH, std::memory_order_relaxed);
    gSrTailFactorBits.store(floatBits(tailF), std::memory_order_relaxed);
}

void srRequestFeatureRebuild() {
    // Capture the size the engine is rendering right now; the sizing callback
    // pins it while the feature is recreated (works for both a mapped slot and
    // "follow the engine").
    gSrRebuildPinW.store(gSrEngRenderW.load(std::memory_order_relaxed), std::memory_order_relaxed);
    gSrRebuildPinH.store(gSrEngRenderH.load(std::memory_order_relaxed), std::memory_order_relaxed);
    gSrRebuildTicks.store(0, std::memory_order_relaxed);
    gSrRebuildPhase.store(1, std::memory_order_relaxed);
    gSrReadoutHold.store(90, std::memory_order_relaxed);
    NR_DEBUG("[sr] feature rebuild requested");
}

void srDriveEngineRequest() {
    void* engine = gSrEngineObject.load(std::memory_order_relaxed);
    if (!engine) {
        return;
    }
    unsigned const wantedQ = chosenQuality();
    if (wantedQ == 0xFFFFFFFFu) {
        return;
    }

    // Mirror the ctx writer. The shim copies the ctx quality into the renderer
    // every frame, so the phase machine lives in srDriveFrameContext; writing the
    // renderer field directly here would be overwritten before the frame builder
    // reads it (this is why the first rebuild attempt did nothing, 2026-10-24).
    unsigned const q = currentQuality(wantedQ);

    unsigned const activeQ    = loadU32(engine, kEngActiveQ);
    unsigned const requestedQ = loadU32(engine, kEngRequestQ);
    float const    activeF    = loadF32(engine, kEngActiveF);
    float const    requestedF = loadF32(engine, kEngRequestF);
    if (activeQ > 8 || requestedQ > 8 || !plausibleFactor(activeF) || !plausibleFactor(requestedF)) {
        return;
    }

    bool     changed = false;
    unsigned newQ    = requestedQ;
    if (q != requestedQ) {
        newQ = q;
        storeU32(engine, kEngRequestQ, newQ);
        changed = true;
    }

    if (changed) {
        static std::uint64_t lastLog = 0;
        auto const          now     = GetTickCount64();
        if (now - lastLog > 1000) {
            lastLog = now;
            nrLog(
                0,
                "[sr] req q=%u->%u (active q=%u f=%.3f)",
                requestedQ,
                newQ,
                activeQ,
                static_cast<double>(activeF)
            );
        }
    }
}

} // namespace neurodragon::nr
