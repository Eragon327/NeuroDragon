#include "neurodragon/nr/D3D12Bridge.h"

#include "neurodragon/Config.h"
#include "neurodragon/Log.h"
#include "neurodragon/Test.h"
#include "neurodragon/nr/NgxApi.h"
#include "neurodragon/nr/NrEncode.h"
#include "neurodragon/nr/NrFeature.h"
#include "neurodragon/nr/NrLog.h"
#include "neurodragon/nr/NrState.h"
#include "neurodragon/nr/NrStamps.h"

#include "neurodragon/Macro.h"

#include "ll/api/i18n/I18n.h"

#include <Windows.h>

#include <d3d12.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

using ll::i18n_literals::operator""_tr;

namespace neurodragon::nr {

void nrNotifyLevelLoaded() { gEngineResetPending.store(true, std::memory_order_relaxed); }

void nrRequestReset() { gResetRequested.store(true, std::memory_order_release); }

void nrRestoreEngineColor(void* engineParams, void* engineColor) {
    void* const target = engineColor ? engineColor : gEngineColor;
    void* const params = engineParams ? engineParams : gSwapParams;
    if (params && target && gColorSwapped) {
        paramSetPtr(params, "Color", target);
        gColorSwapped = false;
        NR_DEBUG("[nr] 把引擎 Color 交还：params=%p color=%p", params, target);
    }
}

bool nrRecord(
    void*    commandList,
    void*    color,
    void*    depth,
    void*    motionVectors,
    unsigned guideWidth,
    unsigned guideHeight,
    float    motionVectorScaleX,
    float    motionVectorScaleY,
    int      depthInverted,
    bool     reset,
    void*    engineParams,
    void*    engineOutput,
    std::uint64_t frame
) {
    if (!gNr.created || !commandList || !color || !depth || !motionVectors) {
        return false;
    }
    auto*          cmd    = static_cast<ID3D12GraphicsCommandList*>(commandList);
    void*          params = gNr.params;
    auto*          output = gNr.output;
    unsigned const w      = gNr.width;
    unsigned const h      = gNr.height;
    // Hotkey reset (docs/L 1.5): consumed once per request, shared by NR and the
    // engine's DLSS so one key press wipes both temporal chains.
    bool const userReset = gResetRequested.exchange(false, std::memory_order_acq_rel);

    // Display only: remember what the engine's DLSS is upscaling into, so the panel
    // can show the real resolution instead of a guess. Described once; the resource
    // is stable for the lifetime of the frame graph.
    if (gNr.engineOutputWidth == 0 && engineOutput) {
        ResourceInfo const info = describe(engineOutput);
        if (info.width && info.height) {
            gNr.engineOutputWidth  = static_cast<unsigned>(info.width);
            gNr.engineOutputHeight = static_cast<unsigned>(info.height);
        }
    }

    // Encode mode actually used when the encoder is available (-1 = the network is
    // fed the raw linear HDR colour, no encode). One variable, because the encode
    // pass and the parameter read-back must agree on it. Auto is TRP's sRGB+shoulder
    // proxy (3), the domain the ratio resolve is written against; 0/1 select the
    // earlier Reinhard encodes for an explicit A/B. config::loadOrCreate() already
    // folded every other value, so this is the only place the id becomes a shader mode.
    int const configuredEncode = config::get().nr.nrEncode >= 0 ? config::get().nr.nrEncode : 3;
    bool const useEncoded = gEncodePso && gEncodedColor;
    // Before upscaling only: remember the engine's own Color before our first swap,
    // so it can be handed back when NR turns off. (After upscaling never swaps the
    // pointer; the caller's "color" there is the engine Output, which must not
    // become the hand-back target.)
    if (color && gNr.placement == 0) {
        if (!gEngineColor && color != static_cast<void*>(gDecodedColor)) {
            gEngineColor = color;
        } else if (gDecodedColor && color == static_cast<void*>(gDecodedColor) && !gColorEchoLogged) {
            gColorEchoLogged = true;
            nrLog(1, "[nr] 引擎参数对象的 Color 仍是我方纹理：引擎没有每帧重写 Color");
        }
    }

    paramSetPtr(params, "DLSSNR.Color", useEncoded ? static_cast<void*>(gEncodedColor) : color);
    paramSetPtr(params, "DLSSNR.Depth", depth);
    paramSetPtr(params, "DLSSNR.MVec", motionVectors);
    paramSetPtr(params, "DLSSNR.Output", output);
    // This runtime aliases Backbuffer to the output resource (TRP does the same
    // for the reconstruction contract): it reads existing pixels for UI
    // correction, so it must be a display-sized texture.
    paramSetPtr(params, "DLSSNR.Backbuffer", output);

    paramSetU32(params, "DLSSNR.ColorSubrectBaseX", 0);
    paramSetU32(params, "DLSSNR.ColorSubrectBaseY", 0);
    paramSetU32(params, "DLSSNR.ColorSubrectWidth", w);
    paramSetU32(params, "DLSSNR.ColorSubrectHeight", h);
    paramSetU32(params, "DLSSNR.OutputSubrectBaseX", 0);
    paramSetU32(params, "DLSSNR.OutputSubrectBaseY", 0);
    paramSetU32(params, "DLSSNR.OutputSubrectWidth", w);
    paramSetU32(params, "DLSSNR.OutputSubrectHeight", h);
    paramSetU32(params, "DLSSNR.BackbufferSubrectBaseX", 0);
    paramSetU32(params, "DLSSNR.BackbufferSubrectBaseY", 0);
    paramSetU32(params, "DLSSNR.BackbufferSubrectWidth", w);
    paramSetU32(params, "DLSSNR.BackbufferSubrectHeight", h);
    paramSetU32(params, "DLSSNR.DepthSubrectBaseX", 0);
    paramSetU32(params, "DLSSNR.DepthSubrectBaseY", 0);
    paramSetU32(params, "DLSSNR.DepthSubrectWidth", guideWidth);
    paramSetU32(params, "DLSSNR.DepthSubrectHeight", guideHeight);
    paramSetU32(params, "DLSSNR.MVecSubrectBaseX", 0);
    paramSetU32(params, "DLSSNR.MVecSubrectBaseY", 0);
    paramSetU32(params, "DLSSNR.MVecSubrectWidth", guideWidth);
    paramSetU32(params, "DLSSNR.MVecSubrectHeight", guideHeight);
    // Optional inputs we do not own: an empty subrect keeps them out of the pass.
    for (char const* name : {"DLSSNR.UI", "DLSSNR.UIAlpha", "DLSSNR.ControlMask"}) {
        paramSetPtr(params, name, nullptr);
    }
    for (char const* prefix : {"UI", "UIAlpha", "ControlMask"}) {
        char name[64];
        std::snprintf(name, sizeof(name), "DLSSNR.%sSubrectBaseX", prefix);
        paramSetU32(params, name, 0);
        std::snprintf(name, sizeof(name), "DLSSNR.%sSubrectBaseY", prefix);
        paramSetU32(params, name, 0);
        std::snprintf(name, sizeof(name), "DLSSNR.%sSubrectWidth", prefix);
        paramSetU32(params, name, 0);
        std::snprintf(name, sizeof(name), "DLSSNR.%sSubrectHeight", prefix);
        paramSetU32(params, name, 0);
    }

    // Motion-vector scale: 1.0 for pixel-space vectors, the render size for
    // normalised ones. Getting this wrong leaves the temporal history fixed to the
    // screen (ghost clouds), because nothing is reprojected.
    //
    // The caller passes the scale the DLSS evaluate itself uses: the engine path
    // writes MV.Scale = Width/Height (normalised vectors), the VV path writes 1.0
    // (prep already multiplied by the render size). Do not fall back to width/height
    // here for VV: that multiplies pixel vectors by 1280 again and only shows while
    // moving. MVecScale= still overrides both axes.
    float const fallbackX = motionVectorScaleX > 0.0f ? motionVectorScaleX : static_cast<float>(w);
    float const fallbackY = motionVectorScaleY > 0.0f ? motionVectorScaleY : static_cast<float>(h);
    float const mvScaleX  = config::get().nr.mvecScale >= 0.0f ? config::get().nr.mvecScale : fallbackX;
    float const mvScaleY  = config::get().nr.mvecScale >= 0.0f ? config::get().nr.mvecScale : fallbackY;
    paramSetF32(params, "DLSSNR.MVecScaleX", mvScaleX);
    paramSetF32(params, "DLSSNR.MVecScaleY", mvScaleY);
    // The runtime's shared keys are unprefixed (measured from the engine's own
    // setup: MV.Scale.X=1485 / MV.Scale.Y=835, Width/Height/OutWidth/OutHeight).
    // Without them the feature sees a zero motion-vector scale, i.e. "the camera
    // never moves": history sticks to the screen (ghost clouds/silhouettes).
    //
    // This object can be the same one the DLSS evaluate reads (VV passes its own
    // capability object). It must carry the same numeric scale, not guideWidth:
    // writing 1280 over the VV value of 1.0 made both NR and DLSS reproject pixel
    // vectors 1280x too far (EXP-0088, only visible while moving).
    unsigned const mvX = static_cast<unsigned>(std::lround(std::max(1.0f, mvScaleX)));
    unsigned const mvY = static_cast<unsigned>(std::lround(std::max(1.0f, mvScaleY)));
    paramSetU32(params, "MV.Scale.X", mvX);
    paramSetU32(params, "MV.Scale.Y", mvY);
    {
        static float lastX = -1.0f;
        static float lastY = -1.0f;
        if (mvScaleX != lastX || mvScaleY != lastY) {
            lastX = mvScaleX;
            lastY = mvScaleY;
            NR_DEBUG("[nr] MV scale %.3f,%.3f (guide %ux%u)", mvScaleX, mvScaleY, guideWidth, guideHeight);
        }
    }
    // Deliberately NOT touching Width/Height/OutWidth/OutHeight here: if this
    // parameter object is the one the engine's own SR also reads, writing our 1:1
    // guide size into OutWidth/OutHeight makes the engine's upscaler write a
    // 1485x835 patch into a 2560x1440 target - a permanently stale-looking picture.
    paramSetU32(params, "Width", guideWidth);
    paramSetU32(params, "Height", guideHeight);
    int style = config::get().nr.style >= 0 ? config::get().nr.style : 0;
#ifdef TEST
    // Sweep=1 (docs/L P1): cycle Style 0..2 per diagnostic window. A TEST-only probe -
    // a hand-edited release config must not be able to drive it.
    if (config::get().nr.sweep == 1) {
        style = (gWindowIndex >= 0 ? gWindowIndex : 0) % 3;
    }
#endif
    paramSetU32(params, "DLSSNR.Style", static_cast<std::uint32_t>(style));

    // Freeze test: with Enabled=0 the feature must not touch the output, so the
    // dump keeps the previous window's content. No stateless "filter" can do that.
    // TEST-only, like the other two sweep probes.
    int enabled = 1;
#ifdef TEST
    if (config::get().nr.sweep == 2) {
        enabled = ((gWindowIndex >= 0 ? gWindowIndex : 0) % 2 == 0) ? 1 : 0;
    }
#endif
    paramSetI32(params, "DLSSNR.Enabled", enabled);
    paramSetI32(params, "DLSSNR.UseAutoMask", 0);
    paramSetI32(params, "DLSSNR.UICorrection", 0);
    int const inverted = config::get().nr.depthInverted >= 0 ? config::get().nr.depthInverted : (depthInverted ? 1 : 0);
    paramSetI32(params, "DLSSNR.DepthInverted", inverted ? 1 : 0);
    bool const resetEveryFrame = config::get().nr.resetEveryFrame != 0;
    bool const effectiveReset  = reset || userReset || resetEveryFrame;
    paramSetI32(params, "DLSSNR.Reset", effectiveReset ? 1 : 0);
#ifdef TEST
    if (effectiveReset) {
        NR_DEBUG(
            "[nr] reset f=%llu user=%d scheduled=%d everyFrame=%d",
            static_cast<unsigned long long>(frame),
            userReset ? 1 : 0,
            reset ? 1 : 0,
            resetEveryFrame ? 1 : 0
        );
    }
#endif
    // 310.x reads both of these as int as well; 0 = keep the axis unflipped.
    paramSetI32(params, "DLSS.Indicator.Invert.X.Axis", 0);
    paramSetI32(params, "DLSS.Indicator.Invert.Y.Axis", 0);
    paramSetF32(params, "DLSSNR.Intensity", config::get().nr.intensity >= 0.0f ? config::get().nr.intensity : 1.0f);
    paramSetF32(
        params,
        "DLSSNR.LocalToneStrength",
        config::get().nr.localToneStrength >= 0.0f ? config::get().nr.localToneStrength : 1.0f
    );
    paramSetF32(
        params,
        "DLSSNR.LocalStructureStrength",
        config::get().nr.localStructureStrength >= 0.0f ? config::get().nr.localStructureStrength : 1.0f
    );
    // 310.x reads -1 as "follow LocalStructureStrength" (TRP's sentinel). Whether
    // this runtime honours it is answered by Sweep=3, which cycles -1/0/1 through
    // the measurement windows instead of being assumed (docs/L P1) - TEST only, so a
    // hand-edited release config cannot turn the knob into a per-window cycle.
    float skinStructure = config::get().nr.skinStructure;
#ifdef TEST
    if (config::get().nr.sweep == 3) {
        skinStructure = static_cast<float>((gWindowIndex >= 0 ? gWindowIndex : 0) % 3) - 1.0f;
    }
#endif
    skinStructure = skinStructure < -1.0f ? -1.0f : (skinStructure > 2.0f ? 2.0f : skinStructure);
    paramSetF32(params, "DLSSNR.SkinStructureStrength", skinStructure);

#ifdef TEST
    static int loggedWindow = -2;
    if (loggedWindow != gWindowIndex) {
        loggedWindow = gWindowIndex;
        NR_DEBUG(
            "[nr] 本窗参数 Style=%d Enabled=%d Intensity=%.2f Skin=%.2f DepthInverted=%d Replace=6 "
            "NrEncode=%d NRReset=%d（窗口 #%d）",
            style,
            enabled,
            static_cast<double>(config::get().nr.intensity >= 0.0f ? config::get().nr.intensity : 1.0f),
            static_cast<double>(skinStructure),
            inverted,
            useEncoded ? configuredEncode : -1,
            config::get().nr.resetEveryFrame,
            gWindowIndex
        );
    }
#endif

    if (!gNr.resourceRoundtripChecked) {
        gNr.resourceRoundtripChecked = true;
        void* const expected         = useEncoded ? static_cast<void*>(gEncodedColor) : color;
        void* const readBack         = paramGetResource(params, "DLSSNR.Color");
        if (readBack == expected) {
            NR_DEBUG("[nr] 资源往返校验 DLSSNR.Color=%p 写入=%p ok", readBack, expected);
        } else {
            nrLog(1, "[nr] 资源往返校验 DLSSNR.Color=%p 写入=%p MISMATCH", readBack, expected);
        }
    }

    D3D12_RESOURCE_STATES const outputBefore =
        gNr.outputWasSrv ? D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON;

    // Adaptive exposure (docs/L 3.2): one 8x8 group reduces a 64x64 grid of the scene
    // into the 1x1 white point texture. It runs before the encode because the encode
    // reads that value, and it is skipped entirely when the switch is off, so the
    // constant-white-point path stays byte-identical.
    if (config::get().nr.adaptiveExposure && gExposure && gEncodedColor && gEncodePso) {
        ID3D12Device* exposureDevice = nullptr;
        if (SUCCEEDED(static_cast<ID3D12Resource*>(color)->GetDevice(
                __uuidof(ID3D12Device),
                reinterpret_cast<void**>(&exposureDevice)
            ))
            && exposureDevice) {
            transition(
                cmd,
                static_cast<ID3D12Resource*>(color),
                D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
            );
            transition(
                cmd,
                gExposure,
                gExposureIsSrv ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS
            );
            writeDescriptors(
                exposureDevice,
                static_cast<ID3D12Resource*>(color),
                static_cast<ID3D12Resource*>(color),
                static_cast<ID3D12Resource*>(color),
                nullptr,
                DXGI_FORMAT_R32_FLOAT,
                gEncodedColor,
                DXGI_FORMAT_R16G16B16A16_FLOAT,
                gExposure,
                DXGI_FORMAT_R32_FLOAT,
                0
            );
            exposureDevice->Release();
            ID3D12DescriptorHeap* exposureHeaps[1] = {gEncodeHeap};
            cmd->SetDescriptorHeaps(1, exposureHeaps);
            cmd->SetComputeRootSignature(gEncodeRoot);
            cmd->SetPipelineState(gEncodePso);
            cmd->SetComputeRootDescriptorTable(0, gpuTable(0));
            // flags bit 1 in this pass means "snap (reset) instead of smoothing".
            unsigned const exposureFlags = gExposureValid ? 0u : 2u;
            setPassConstants(
                cmd,
                8,
                8,
                30u,
                config::get().nr.exposureBias,
                exposureRate(),
                0.0f,
                1.0f,
                exposureFlags,
                0.0f,
                static_cast<float>(gNr.domainWidth),
                static_cast<float>(gNr.domainHeight),
                0.0f,
                0.0f,
                1.0f,
                1.0f
            );
            cmd->Dispatch(1, 1, 1);
            D3D12_RESOURCE_BARRIER exposureBarrier{};
            exposureBarrier.Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            exposureBarrier.UAV.pResource = gExposure;
            cmd->ResourceBarrier(1, &exposureBarrier);
            transition(
                cmd,
                gExposure,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
            );
            gExposureIsSrv = true;
            gExposureValid = true;
            transition(
                cmd,
                static_cast<ID3D12Resource*>(color),
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE
            );
        }
    }
    bool const adaptive = adaptiveExposureOn();

    if (useEncoded) {
        // HDR → LDR encode into our own texture; the feature reads that instead.
        ID3D12Device* device = nullptr;
        if (SUCCEEDED(
                static_cast<ID3D12Resource*>(color)
                    ->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))
            )
            && device) {
            transition(
                cmd,
                static_cast<ID3D12Resource*>(color),
                D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
            );
            transition(
                cmd,
                gEncodedColor,
                gEncodedIsSrv ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS
            );
            writeDescriptors(
                device,
                static_cast<ID3D12Resource*>(color),
                static_cast<ID3D12Resource*>(color),
                static_cast<ID3D12Resource*>(color),
                adaptive ? gExposure : nullptr,
                DXGI_FORMAT_R32_FLOAT,
                gEncodedColor,
                DXGI_FORMAT_R16G16B16A16_FLOAT,
                nullptr,
                DXGI_FORMAT_R32_FLOAT,
                6
            );
            device->Release();

            ID3D12DescriptorHeap* heaps[1] = {gEncodeHeap};
            cmd->SetDescriptorHeaps(1, heaps);
            cmd->SetComputeRootSignature(gEncodeRoot);
            cmd->SetPipelineState(gEncodePso);
            cmd->SetComputeRootDescriptorTable(0, gpuTable(6));
            // The network is fed TRP's encoded proxy (sRGB + shoulder) by default; a
            // hand-set NrEncode 0/1 keeps the earlier Reinhard encode for A/B.
            // Scaled input (docs/L 2.1): the encode writes the feature extent while the
            // source is the full render size, so the shader needs both.
            bool const     scaledEncode = w != gNr.domainWidth || h != gNr.domainHeight;
            unsigned const encMode      = scaledEncode
                                            ? (configuredEncode == 3 ? 13u : 10u)
                                            : static_cast<unsigned>(configuredEncode);
            setPassConstants(
                cmd,
                w,
                h,
                encMode,
                config::get().nr.whitePoint,
                1.0f,
                1.0f,
                config::get().nr.maxRatio,
                adaptive ? 2u : 0u,
                0.0f,
                static_cast<float>(gNr.domainWidth),
                static_cast<float>(gNr.domainHeight),
                0.0f,
                0.0f,
                1.0f,
                1.0f
            );
            nrStampBegin(cmd, frame, 2);
            cmd->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1);
            D3D12_RESOURCE_BARRIER uavBarrier{};
            uavBarrier.Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavBarrier.UAV.pResource = gEncodedColor;
            cmd->ResourceBarrier(1, &uavBarrier);
            nrStampEnd(cmd, frame, 2);
            transition(
                cmd,
                gEncodedColor,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
            );
            gEncodedIsSrv = true;
            transition(
                cmd,
                static_cast<ID3D12Resource*>(color),
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE
            );
        }
    } else {
        transition(
            cmd,
            static_cast<ID3D12Resource*>(color),
            D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
        );
    }

    // The composite and our SR run *after* our NR evaluate (see below): taking
    // last frame's NR result made our SR input one frame stale, which the SR then
    // re-projected with this frame's motion vectors -> a screen-space-fixed ghost.

    transition(
        cmd,
        static_cast<ID3D12Resource*>(depth),
        D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
    );
    transition(
        cmd,
        static_cast<ID3D12Resource*>(motionVectors),
        D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
    );
    transition(cmd, output, outputBefore, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    nrStampBegin(cmd, frame, 3);
    int const evaluateRet = gNr.evaluate(commandList, gNr.feature, params, nullptr, nullptr);
    nrStampEnd(cmd, frame, 3);
    if (evaluateRet == 1) {
        ++gNr.evalCount;
#ifdef TEST
        if (gNr.rebuilds > 0 && gNr.evalCount - gNr.lastRebuildEval < kMinEvalsBetweenRebuilds) {
            NR_DEBUG("[nr] resize throttle: evaluated current extent (evalCount=%u)", gNr.evalCount);
        }
#endif
    } else {
        ++gNr.evalFailures;
#ifdef TEST
        if (gNr.evalFailures <= 3) {
            // 0xBAD00005 is InvalidParameter: name the numbers the runtime compared.
            ResourceInfo const colorInfo = describe(color);
            ResourceInfo const outInfo   = describe(output);
            NR_DEBUG(
                "[nr] eval failed: ret=0x%08X color=%ux%u fmt=%u out=%ux%u fmt=%u "
                "feature=%ux%u params=%ux%u paramsOut=%ux%u subrect=%ux%u",
                static_cast<unsigned>(evaluateRet),
                colorInfo.width,
                colorInfo.height,
                colorInfo.format,
                outInfo.width,
                outInfo.height,
                outInfo.format,
                gNr.width,
                gNr.height,
                paramGetU32(params, "Width"),
                paramGetU32(params, "Height"),
                paramGetU32(params, "OutWidth"),
                paramGetU32(params, "OutHeight"),
                w,
                h
            );
        }
#endif
        // Never silently accept a failed network evaluation: the output texture then
        // keeps whatever it held (a previous view), and the composite would inject
        // that stale frame into the current one.
        static int failed = 0;
        if (failed < 10) {
            ++failed;
            neurodragon::log::write(
                2,
                "nr.error.evalFailed"_tr(
                    static_cast<unsigned>(evaluateRet),
                    getReason(static_cast<std::uint32_t>(evaluateRet)),
                    failed
                )
            );
        }
    }

    transition(cmd, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    if (!useEncoded) {
        transition(
            cmd,
            static_cast<ID3D12Resource*>(color),
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE
        );
    }
    transition(
        cmd,
        static_cast<ID3D12Resource*>(depth),
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE
    );
    transition(
        cmd,
        static_cast<ID3D12Resource*>(motionVectors),
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE
    );
    gNr.outputWasSrv = true;

    // Same frame: composite this frame's NR result onto this frame's Color, then
    // let the engine's own DLSS upscale it. The ratio resolve is the only composite
    // (the bounded-gain one is gone) and it always runs - there is no mode that skips
    // the picture, which is what made the four Ratio knobs dead before 2026-10-24
    // (docs/L 1.1).
    bool const wantComposite = engineParams != nullptr;
    bool       composited    = false;
    if (wantComposite) {
        // The engine never resets its own DLSS when a world loads, so its history
        // keeps whatever was on screen when the previous world was left - the
        // "ghost that survives a save reload and shows the first frame of the
        // level" symptom. Reset is a one-shot key on the engine's parameter object
        // (no DLSS. prefix); leaving it at 1 would wipe the history every frame.
        static bool clearEngineReset = false;
        if (gEngineResetPending.exchange(false, std::memory_order_relaxed) || userReset) {
            paramSetI32(static_cast<void*>(engineParams), "Reset", 1);
            clearEngineReset = true;
            NR_DEBUG("[nr] 一次性重置：给引擎 DLSS 发一次 Reset=1（进存档或热键）");
        } else if (clearEngineReset) {
            clearEngineReset = false;
            paramSetI32(static_cast<void*>(engineParams), "Reset", 0);
        }
        // SRReset=1: wipe the engine's history every frame (diagnostic only).
        // Must not run when the switch is off: it would overwrite the one-shot
        // Reset=1 above with 0 before the engine ever sees it.
        if (config::get().nr.srResetEveryFrame != 0) {
            paramSetI32(static_cast<void*>(engineParams), "Reset", 1);
        }
    }
    // A failed evaluation leaves the previous result in the output texture; compositing
    // it would inject that stale frame. Skipping one composite is invisible, so the
    // guard also stands in for TRP's "did the model answer anywhere" check at our
    // level (the empty-first-evaluation case is already covered by evalCount > 2).
    if (wantComposite && evaluateRet == 1 && gEncodePso && gEncodedColor && gDecodedColor && gNr.evalCount > 2) {
        nrStampBegin(cmd, frame, 4);
        compositeRatio(
            cmd,
            static_cast<ID3D12Resource*>(color),
            // Both encode paths restore Color to ALL_SHADER_RESOURCE before this
            // point (the encode pass ends with the reverse transition, and the
            // no-encode path restores after the evaluation). Passing the real state
            // matters for the after placement, which then copies into Output.
            D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
            engineParams,
            engineOutput,
            gNr.domainWidth,
            gNr.domainHeight,
            w,
            h
        );
        nrStampEnd(cmd, frame, 4);
        composited = true;
    }

    // Read-back shows the mode that actually ran, not a raw config value: there is one
    // composite now, so `replace` always reports 6 and `compositeMode` 4 (native) or
    // 6 (network ran at a smaller extent).
    NrFrameParams snapshot{};
    snapshot.valid          = true;
    snapshot.replace        = 6;
    bool const scaledInput  = w != gNr.domainWidth || h != gNr.domainHeight;
    snapshot.compositeMode  = composited ? (scaledInput ? 6 : 4) : -1;
    snapshot.encodeMode     = useEncoded ? configuredEncode : -1;
    snapshot.style          = style;
    snapshot.networkPreset  = config::get().nr.networkPreset == 1 ? 1 : 0;
    snapshot.intensity      = config::get().nr.intensity >= 0.0f ? config::get().nr.intensity : 1.0f;
    snapshot.localTone      = config::get().nr.localToneStrength >= 0.0f ? config::get().nr.localToneStrength : 1.0f;
    snapshot.localStructure = config::get().nr.localStructureStrength >= 0.0f ? config::get().nr.localStructureStrength : 1.0f;
    snapshot.skinStructure  = skinStructure;
    snapshot.reset          = (reset || userReset || (config::get().nr.resetEveryFrame != 0)) ? 1 : 0;
    snapshot.mvScaleX       = mvScaleX;
    snapshot.mvScaleY       = mvScaleY;
    snapshot.compare        = config::get().nr.compare != 0;
    snapshot.compareSplit   = config::get().nr.compareSplit;
    snapshot.broad          = config::get().nr.broad;
    snapshot.detail         = config::get().nr.detail;
    snapshot.adaptiveExposure = adaptiveExposureOn();
    snapshot.exposureBias     = config::get().nr.exposureBias;
    snapshot.inputPercent   = (w == gNr.domainWidth && h == gNr.domainHeight)
                                  ? 100
                                  : static_cast<int>(inputPercentFromConfig());
    snapshot.featureWidth   = w;
    snapshot.featureHeight  = h;
    snapshot.placement      = gNr.placement == 1 ? 1 : 0;
    snapshot.afterFallback  = gNr.afterFallback;
    snapshot.domainWidth    = gNr.domainWidth;
    snapshot.domainHeight   = gNr.domainHeight;
    snapshot.renderWidth    = gNr.renderWidth;
    snapshot.renderHeight   = gNr.renderHeight;
    snapshot.guideWidth     = guideWidth;
    snapshot.guideHeight    = guideHeight;
    snapshot.rendered       = evaluateRet == 1;
    publishFrameParams(snapshot);
    static unsigned calls = 0;
    ++calls;
    if (evaluateRet != 1 && calls < 8) {
        neurodragon::log::write(
            2,
            "nr.error.engineEvalFailed"_tr(
                static_cast<unsigned>(evaluateRet),
                getReason(static_cast<std::uint32_t>(evaluateRet)),
                calls
            )
        );
    }
    return evaluateRet == 1;
}

} // namespace neurodragon::nr
