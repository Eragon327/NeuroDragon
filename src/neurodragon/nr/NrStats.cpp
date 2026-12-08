#include "neurodragon/nr/D3D12Bridge.h"

#include "neurodragon/Test.h"
#include "neurodragon/nr/NgxApi.h"
#include "neurodragon/nr/NrState.h"
#include "neurodragon/nr/NrStamps.h"
#include "neurodragon/nr/SrState.h"

#include <Windows.h>

#include <d3d12.h>

#include <atomic>
#include <cstdint>

namespace neurodragon::nr {

SrEngineStats srEngineStats() {
    SrEngineStats stats;
    stats.valid      = gSrEngValid.load(std::memory_order_relaxed);
    stats.calls      = gSrEngCalls.load(std::memory_order_relaxed);
    stats.ctxMode    = gSrCtxMode.load(std::memory_order_relaxed);
    stats.ctxQuality = gSrCtxQuality.load(std::memory_order_relaxed);
    stats.ctxBools   = gSrCtxBools.load(std::memory_order_relaxed);
    stats.ctxFactor  = bitsFloat(gSrCtxFactorBits.load(std::memory_order_relaxed));
    stats.ctxExtra   = bitsFloat(gSrCtxExtraBits.load(std::memory_order_relaxed));
    stats.activeQ    = gSrActiveQ.load(std::memory_order_relaxed);
    stats.requestedQ = gSrRequestedQ.load(std::memory_order_relaxed);
    stats.activeF    = bitsFloat(gSrActiveFBits.load(std::memory_order_relaxed));
    stats.requestedF = bitsFloat(gSrRequestedFBits.load(std::memory_order_relaxed));
    stats.renderW    = gSrEngRenderW.load(std::memory_order_relaxed);
    stats.renderH    = gSrEngRenderH.load(std::memory_order_relaxed);
    stats.tailFactor = bitsFloat(gSrTailFactorBits.load(std::memory_order_relaxed));
    return stats;
}

SrStats srPanelStats() {
    SrStats stats;
    stats.wrapped       = gSrOriginal.load(std::memory_order_relaxed) != nullptr;
    stats.callbackCount = gSrCallbackCount.load(std::memory_order_relaxed);
    stats.cbDisplayW    = gSrDisplayW.load(std::memory_order_relaxed);
    stats.cbDisplayH    = gSrDisplayH.load(std::memory_order_relaxed);
    stats.cbRenderW     = gSrRenderW.load(std::memory_order_relaxed);
    stats.cbRenderH     = gSrRenderH.load(std::memory_order_relaxed);
    stats.cbQuality     = gSrQuality.load(std::memory_order_relaxed);
    stats.cbSharpness   = bitsFloat(gSrSharpBits.load(std::memory_order_relaxed));
    stats.dynMinW       = gSrDynMinW.load(std::memory_order_relaxed);
    stats.dynMinH       = gSrDynMinH.load(std::memory_order_relaxed);
    stats.dynMaxW       = gSrDynMaxW.load(std::memory_order_relaxed);
    stats.dynMaxH       = gSrDynMaxH.load(std::memory_order_relaxed);
    stats.quality       = gEngineQuality.load(std::memory_order_relaxed);
    stats.flags         = gEngineFlags.load(std::memory_order_relaxed);
    stats.preset        = gEnginePreset.load(std::memory_order_relaxed);
    stats.sharpness     = bitsFloat(gEngineSharpBits.load(std::memory_order_relaxed));
    stats.rebuilding    = gSrRebuildPhase.load(std::memory_order_relaxed) != 0
                       || gSrReadoutHold.load(std::memory_order_relaxed) != 0;
    stats.evalCount        = gSrEvalCount.load(std::memory_order_relaxed);
    stats.evalFailures     = gSrEvalFailures.load(std::memory_order_relaxed);
    stats.inputFormat      = gSrInputFormat.load(std::memory_order_relaxed);
    stats.inputFormatValid = gSrInputFormatValid.load(std::memory_order_relaxed);
    stats.jitterX          = bitsFloat(gSrJitterXBits.load(std::memory_order_relaxed));
    stats.jitterY          = bitsFloat(gSrJitterYBits.load(std::memory_order_relaxed));
    stats.callbackWrapped    = stats.wrapped;
    stats.frameContextHook   = gSrFrameCtxHook.load(std::memory_order_relaxed);
    stats.factorTable        = gSrFactorTable.load(std::memory_order_relaxed);
    stats.createOverridesRan = gSrCreateSeen.load(std::memory_order_relaxed);
    return stats;
}

PanelStats nrPanelStats() {
    PanelStats stats;
    stats.featureAttempted = gNr.attempted;
    stats.featureCreated   = gNr.created;
    stats.stampsActive     = stampsActive();
    stats.modelAvailable   = modelAvailable();
    stats.evalCount      = gNr.evalCount;
    stats.evalFailures   = gNr.evalFailures;
    stats.lastError      = gNr.lastError;
    // Sizes come from the engine's own frame (published every evaluation), so the
    // monitor keeps showing them with NR off or unloaded; the feature's numbers are
    // only the fallback for the frames before the first publication.
    stats.renderWidth    = gEngineFrame.renderWidth ? gEngineFrame.renderWidth : gNr.width;
    stats.renderHeight   = gEngineFrame.renderHeight ? gEngineFrame.renderHeight : gNr.height;
    stats.outputWidth    = gEngineFrame.outputWidth ? gEngineFrame.outputWidth : gNr.engineOutputWidth;
    stats.outputHeight   = gEngineFrame.outputHeight ? gEngineFrame.outputHeight : gNr.engineOutputHeight;
    stats.placement      = gNr.created && gNr.placement == 1 ? 1 : 0;
    stats.afterFallback  = gNr.afterFallback;
    stats.domainWidth    = gNr.domainWidth;
    stats.domainHeight   = gNr.domainHeight;
    stats.guideWidth     = gNr.renderWidth;
    stats.guideHeight    = gNr.renderHeight;

    stats.nrSamples     = gStampMedianCount[0].load(std::memory_order_relaxed);
    stats.engineSamples = gStampMedianCount[1].load(std::memory_order_relaxed);
    if (stats.nrSamples != 0) {
        stats.nrMs  = gStampMedianMs[0].load(std::memory_order_relaxed);
        stats.hasNr = true;
    }
    if (stats.engineSamples != 0) {
        stats.engineMs  = gStampMedianMs[1].load(std::memory_order_relaxed);
        stats.hasEngine = true;
    }
    auto readStage = [](int id, unsigned& samples, double& ms, bool& has) {
        samples = gStampMedianCount[id].load(std::memory_order_relaxed);
        if (samples != 0) {
            ms  = gStampMedianMs[id].load(std::memory_order_relaxed);
            has = true;
        }
    };
    readStage(2, stats.encodeSamples, stats.encodeMs, stats.hasEncode);
    readStage(3, stats.evaluateSamples, stats.evaluateMs, stats.hasEvaluate);
    readStage(4, stats.compositeSamples, stats.compositeMs, stats.hasComposite);
    readStage(5, stats.rcasSamples, stats.rcasMs, stats.hasRcas);
    return stats;
}

NrFrameParams nrFrameParams() {
    // Seqlock reader: retry while the render thread is publishing, give up after a
    // few attempts (the panel then draws dashes for one frame, never a torn row).
    for (int attempt = 0; attempt < 4; ++attempt) {
        unsigned const before = gParamSeq.load(std::memory_order_acquire);
        if ((before & 1u) != 0u) {
            continue;
        }
        unsigned const slot  = gParamCurrent.load(std::memory_order_acquire) & 1u;
        NrFrameParams  copy  = gParamSlots[slot];
        unsigned const after = gParamSeq.load(std::memory_order_acquire);
        if (before == after) {
            return copy;
        }
    }
    return {};
}

} // namespace neurodragon::nr
