#include "neurodragon/nr/NrFeature.h"

#include "neurodragon/Config.h"
#include "neurodragon/Log.h"
#include "neurodragon/Test.h"
#include "neurodragon/nr/NgxApi.h"
#include "neurodragon/nr/NrEncode.h"
#include "neurodragon/nr/NrLog.h"
#include "neurodragon/nr/NrModulePathHook.h"
#include "neurodragon/nr/NrStamps.h"
#include "neurodragon/nr/NrState.h"

#include "neurodragon/Macro.h"

// After Macro.h: this header pulls LeviLamina through ll::mod::NativeMod, and the
// engine headers must not see <d3d12.h> first (docs/decisions/0004 §2).
#include "neurodragon/utils/Utils.h"

#include "ll/api/i18n/I18n.h"

#include <Windows.h>

#include <d3d12.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using ll::i18n_literals::operator""_tr;

namespace neurodragon::nr {

constexpr int kInputPercentChoices[] = {50, 66, 100};

int inputPercentFromConfig() {
    int const wanted = config::get().nr.inputPercent;
    for (int candidate : kInputPercentChoices) {
        if (wanted == candidate) {
            return candidate;
        }
    }
    return 100;
}

unsigned scaledExtent(unsigned extent, int percent) {
    unsigned const scaled = static_cast<unsigned>(
        (static_cast<unsigned long long>(extent) * static_cast<unsigned>(percent) + 50ull) / 100ull
    );
    return scaled ? scaled : 1u;
}

// Percentage in effect for a placement. The after stage is 100% by definition
// (docs/N): it processes the display-sized Output. Input scaling stays a
// before-stage knob until the optional after cost-reduction stage (docs/N P3).
int featurePercent(int placement) {
    if (placement == 1) {
        return 100;
    }
    int const configured = inputPercentFromConfig();
    if (gNr.scaleDisabled && configured != gNr.failedPercent) {
        gNr.scaleDisabled = false;
    }
    return gNr.scaleDisabled ? 100 : configured;
}

// Feature extent for this frame/placement: the domain (the extent NR processes)
// times the percentage in effect. The guides are independent of this size.
void featureExtent(unsigned domainWidth, unsigned domainHeight, int percent, unsigned& featureWidth, unsigned& featureHeight) {
    featureWidth  = percent == 100 ? domainWidth : scaledExtent(domainWidth, percent);
    featureHeight = percent == 100 ? domainHeight : scaledExtent(domainHeight, percent);
}






bool gpuIsIdle(ID3D12Device* device) {
    auto* queue = static_cast<ID3D12CommandQueue*>(gGameQueue);
    if (!device || !queue) {
        return false;
    }
    ID3D12Fence* fence = nullptr;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) || !fence) {
        return false;
    }
    HANDLE event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    bool   idle  = false;
    // 3 s: the render thread is blocked here, so a removed device must not turn a
    // resolution change into a frozen client.
    if (event && SUCCEEDED(queue->Signal(fence, 1))) {
        if (fence->GetCompletedValue() >= 1) {
            idle = true;
        } else if (SUCCEEDED(fence->SetEventOnCompletion(1, event))) {
            idle = ::WaitForSingleObject(event, 3000) == WAIT_OBJECT_0;
        }
    }
    if (event) {
        ::CloseHandle(event);
    }
    fence->Release();
    return idle;
}

void releaseRetired(ID3D12Device* device) {
    if (gRetiredFeatures.empty() && gRetiredResources.empty()) {
        return;
    }
    if (!gpuIsIdle(device)) {
        NR_DEBUG(
            "[nr] 退役对象暂不释放（queue=%p，%zu feature / %zu 纹理仍持有）",
            gGameQueue,
            gRetiredFeatures.size(),
            gRetiredResources.size()
        );
        return;
    }
    for (void* feature : gRetiredFeatures) {
        if (gNr.release) {
            gNr.release(feature);
        }
    }
    for (ID3D12Resource* resource : gRetiredResources) {
        resource->Release();
    }
    gRetiredFeatures.clear();
    gRetiredResources.clear();
}

void retire(void* feature, ID3D12Resource* output, ID3D12Resource* encoded, ID3D12Resource* decoded) {
    if (feature) {
        gRetiredFeatures.push_back(feature);
    }
    for (ID3D12Resource* resource : {output, encoded, decoded}) {
        if (resource) {
            gRetiredResources.push_back(resource);
        }
    }
}


// ---------------------------------------------------------------------------
// Own-device probe: TRP initialises NGX with a D3D12 device *it* created, while
// this mod hands over the engine's device. If the runtime refuses the engine's
// device, initialising against a fresh device for the same adapter is the one
// remaining difference we can test without touching the frame path.
// ---------------------------------------------------------------------------
namespace {

using D3D12CreateDeviceFn = HRESULT (*)(IUnknown*, int, REFIID, void**);

IDXGIAdapter1* findAdapter(ID3D12Device* device) {
    LUID const luid = device->GetAdapterLuid();
    HMODULE    dxgi = LoadLibraryW(L"dxgi.dll");
    if (!dxgi) {
        return nullptr;
    }
    using CreateFactory1Fn       = HRESULT (*)(REFIID, void**);
    auto const     createFactory = reinterpret_cast<CreateFactory1Fn>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
    IDXGIFactory1* factory       = nullptr;
    if (!createFactory || FAILED(createFactory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))
        || !factory) {
        FreeLibrary(dxgi);
        return nullptr;
    }
    IDXGIAdapter1* chosen = nullptr;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* candidate = nullptr;
        if (factory->EnumAdapters1(i, &candidate) != S_OK || !candidate) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        candidate->GetDesc1(&desc);
        if (desc.AdapterLuid.LowPart == luid.LowPart && desc.AdapterLuid.HighPart == luid.HighPart) {
            chosen = candidate;
            break;
        }
        candidate->Release();
    }
    factory->Release();
    FreeLibrary(dxgi);
    return chosen;
}

// The start-up model choice came from EnumDisplayDevicesW, because load() must not
// load DXGI (EXP-0122/0123). This is the one place where the answer is
// authoritative: the device's own adapter. nr::modelNoteRenderAdapter() logs it and,
// while the core has not loaded a model yet, re-picks the build for it.
void noteRenderAdapter(ID3D12Device* device) {
    IDXGIAdapter1* adapter = findAdapter(device);
    if (!adapter) {
        nrLog(1, "[nr] render adapter: the device LUID is not in the DXGI adapter list");
        return;
    }
    DXGI_ADAPTER_DESC1 desc{};
    if (SUCCEEDED(adapter->GetDesc1(&desc))) {
        modelNoteRenderAdapter(desc.VendorId, desc.DeviceId, utils::toUtf8(desc.Description));
    } else {
        nrLog(1, "[nr] render adapter: GetDesc1 failed");
    }
    adapter->Release();
}


} // namespace

// ---------------------------------------------------------------------------
// "Why is feature 0x12 rejected?" - NVSDK_NGX_D3D12_GetFeatureRequirements.
// The structs below mirror nvsdk_ngx_defs.h; the NGX headers themselves stay out
// of this translation unit (docs/D §4 pitfall 5). Diagnostics only, TEST build.
// ---------------------------------------------------------------------------
#ifdef TEST
namespace {

struct NgxProjectIdDesc {
    char const* projectId;
    int         engineType;
    char const* engineVersion;
};

struct NgxAppIdentifier {
    int identifierType; // 0 = application id, 1 = project id
    union {
        NgxProjectIdDesc   desc;
        unsigned long long appId;
    } v;
};

struct NgxDiscoveryInfo {
    int              sdkVersion;
    int              featureId;
    NgxAppIdentifier identifier;
    wchar_t const*   appDataPath;
    void const*      featureInfo;
};

struct NgxFeatureRequirement {
    int      featureSupported; // 0 = supported; bitfield of NVSDK_NGX_FeatureSupportResult_*
    unsigned minHwArchitecture;
    char     minOsVersion[255];
};

using GetFeatureRequirementsFn = int (*)(void*, NgxDiscoveryInfo const*, NgxFeatureRequirement*);

void logFeatureRequirementsFrom(void* function, ID3D12Device* device, wchar_t const* dataPath, char const* tag) {
    auto const fn = reinterpret_cast<GetFeatureRequirementsFn>(function);
    if (!fn) {
        NR_DEBUG("[nr] %s 没有 GetFeatureRequirements", tag);
        return;
    }

    IDXGIAdapter1* adapter = nullptr;
    LUID const     luid    = device->GetAdapterLuid();
    HMODULE        dxgi    = LoadLibraryW(L"dxgi.dll");
    if (dxgi) {
        using CreateFactory1Fn       = HRESULT (*)(REFIID, void**);
        auto const     createFactory = reinterpret_cast<CreateFactory1Fn>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
        IDXGIFactory1* factory       = nullptr;
        if (createFactory && SUCCEEDED(createFactory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))
            && factory) {
            for (UINT i = 0;; ++i) {
                IDXGIAdapter1* candidate = nullptr;
                if (factory->EnumAdapters1(i, &candidate) != S_OK || !candidate) {
                    break;
                }
                DXGI_ADAPTER_DESC1 desc{};
                candidate->GetDesc1(&desc);
                if (desc.AdapterLuid.LowPart == luid.LowPart && desc.AdapterLuid.HighPart == luid.HighPart) {
                    adapter = candidate;
                    break;
                }
                candidate->Release();
            }
            factory->Release();
        }
        FreeLibrary(dxgi);
    }

    static constexpr int kFeatures[] = {0x12, 0x01}; // NR, then DLSS SR as control
    for (int const feature : kFeatures) {
        NgxDiscoveryInfo info{};
        info.sdkVersion                = kNrFeatureApiVersion;
        info.featureId                 = feature;
        info.identifier.identifierType = 0;
        info.identifier.v.appId        = kNrGenericCmsId;
        info.appDataPath               = dataPath;
        info.featureInfo               = nullptr;
        NgxFeatureRequirement requirement{};
        int const             ret = fn(adapter, &info, &requirement);
        nrLog(
            ret == 1 && requirement.featureSupported == 0 ? 3 : 1,
            "[nr] %s GetFeatureRequirements(0x%02X) ret=0x%08X supported=%d "
            "(0=ok,1=check,2=driver,4=adapter,8=os,16=notimpl) minHW=0x%X minOS=%s",
            tag,
            feature,
            static_cast<unsigned>(ret),
            requirement.featureSupported,
            requirement.minHwArchitecture,
            requirement.minOsVersion
        );
    }
    if (adapter) {
        adapter->Release();
    }
}

} // namespace

#endif


void nrSetWindowIndex(int index) { gWindowIndex = index; }


void nrSetEngineInit(unsigned long long appId, wchar_t const* dataPath) {
    if (appId) {
        gEngineAppId = appId;
    }
    if (dataPath) {
        gEngineDataPath = dataPath;
    }
}

bool nrEngineInitCaptured(unsigned long long* appId, wchar_t* dataPath, unsigned capacity) {
    if (appId) {
        *appId = gEngineAppId;
    }
    if (dataPath && capacity) {
        dataPath[0] = 0;
        if (!gEngineDataPath.empty()) {
            unsigned const chars = static_cast<unsigned>(gEngineDataPath.size() < capacity ? gEngineDataPath.size() : capacity - 1);
            std::memcpy(dataPath, gEngineDataPath.data(), static_cast<std::size_t>(chars) * sizeof(wchar_t));
            dataPath[chars] = 0;
        }
    }
    return gEngineAppId != 0;
}

bool nrCreate(
    void*    commandList,
    void*    colorResource,
    unsigned width,
    unsigned height,
    void*    outputResource,
    int      placement,
    void*    engineParams,
    void*    createFeature,
    void*    evaluateFeature
) {
    if (gNr.shutdown) {
        return false;
    }
    if (gNr.attempted) {
        return gNr.created;
    }
    gNr.attempted = true;
    if (!commandList || !colorResource || !width || !height) {
        nrLog(2, "[nr] create: incomplete arguments (cl=%p color=%p %ux%u)", commandList, colorResource, width, height);
        return false;
    }
    if (!createFeature || !evaluateFeature) {
        nrLog(2, "[nr] create: original NGX exports missing");
        return false;
    }

    // One stage for the whole creation: the output texture, the shader compile, the
    // timestamp heap and the NGX call that makes the core load the 264 MB model. Each
    // of those has been the slow part at some point, and this pair reports which.
    // The model itself gets its own nested stage below.
    log::Stage createStage{"log.stage.nrCreate"};

    auto*         color  = static_cast<ID3D12Resource*>(colorResource);
    ID3D12Device* device = nullptr;
    if (FAILED(color->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) || !device) {
        nrLog(2, "[nr] create: no ID3D12Device from Color");
        createStage.markFailed();
        return false;
    }

    // Which adapter really renders decides whether the model placed at load() is the
    // right generation (docs/specs/nr.md "RTX 模型选择"). One-shot, before the core
    // is asked for the feature.
    noteRenderAdapter(device);
    // Gate 1 of the core's model check needs a module (wintrust), which load() must
    // not load (EXP-0122/0123). Here the loader is free and the core has not opened
    // the model yet, so this is the last chance to put an accepted build in place.
    modelPrepareForCreate();

    // Two extents exist (docs/N). The *domain* is what NR processes: the engine's
    // render size before upscaling (the scene subrect inside Color) or the engine
    // Output's display size after it. The guides (Depth/MVec) stay render-sized.
    int                 targetPlacement = placement == 1 ? 1 : 0;
    D3D12_RESOURCE_DESC colorDesc       = color->GetDesc();
    D3D12_RESOURCE_DESC domainDesc      = colorDesc;
    // The Evaluator reads Color, so the domain can never be larger than that
    // resource; the parameter object's Width/Height can run ahead of it for a frame
    // when the engine switches its upscaling mode (EXP-0295: a 2560x1369 feature on a
    // 1920x1026 Color made every EvaluateFeature answer 0xBAD00005).
    unsigned            domainWidth =
        colorDesc.Width && colorDesc.Width < width ? static_cast<unsigned>(colorDesc.Width) : width;
    unsigned            domainHeight =
        colorDesc.Height && colorDesc.Height < height ? static_cast<unsigned>(colorDesc.Height) : height;
    if (targetPlacement == 1) {
        auto* output = static_cast<ID3D12Resource*>(outputResource);
        if (!output) {
            nrLog(1, "[nr] create: placement=after 但没有引擎 Output，本次按放大前创建");
            targetPlacement = 0;
        } else {
            domainDesc   = output->GetDesc();
            domainWidth  = static_cast<unsigned>(domainDesc.Width);
            domainHeight = static_cast<unsigned>(domainDesc.Height);
            // The encode/composite bind Color through a fixed RGBA16F SRV. The
            // engine's Output is RGBA16F today (J §9); a different format would be
            // read as garbage, so refuse the after side instead of showing it.
            if (domainDesc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) {
                nrLog(
                    1,
                    "[nr] placement=after: Output 格式 %u 不是 RGBA16F，本次回落到放大前",
                    static_cast<unsigned>(domainDesc.Format)
                );
                targetPlacement   = 0;
                gNr.afterFallback = true;
                domainDesc        = colorDesc;
                domainWidth       = width;
                domainHeight      = height;
            }
        }
    }
    // Allocate for the larger of the two domains once, so a later placement switch
    // or resize only rebuilds the feature. The format must be the RGBA16F the
    // encode/composite bind (the engine's Color and Output both are).
    D3D12_RESOURCE_DESC const texDesc = domainDesc.Width > colorDesc.Width || domainDesc.Height > colorDesc.Height
                                           ? domainDesc
                                           : colorDesc;
    HRESULT const             createHr = createColorSizedTexture(device, texDesc, &gNr.output);
    if (FAILED(createHr)) {
        nrLog(
            2,
            "[nr] output texture creation failed 0x%08X (%llux%llu fmt=%u)",
            static_cast<unsigned>(createHr),
            static_cast<unsigned long long>(texDesc.Width),
            static_cast<unsigned long long>(texDesc.Height),
            static_cast<unsigned>(texDesc.Format)
        );
        createStage.markFailed();
        return false;
    }
    // Input scaling (docs/L 2.1) applies to the domain extent: the feature's work
    // extent can be smaller than what NR sees, and every texture stays domain-sized
    // (the low-resolution image lives in the top-left region). After upscaling is
    // always 100% for now (docs/N P3 is the optional cost-reduction stage).
    int      percent       = featurePercent(targetPlacement);
    unsigned featureWidth  = 0;
    unsigned featureHeight = 0;
    featureExtent(domainWidth, domainHeight, percent, featureWidth, featureHeight);
    gNr.placement    = targetPlacement;
    gNr.domainWidth  = domainWidth;
    gNr.domainHeight = domainHeight;
    gNr.renderWidth  = width;
    gNr.renderHeight = height;
    gNr.width        = featureWidth;
    gNr.height       = featureHeight;
    gNr.texWidth     = static_cast<unsigned>(texDesc.Width);
    gNr.texHeight    = static_cast<unsigned>(texDesc.Height);
    NR_DEBUG(
        "[nr] create：placement=%s 域 %ux%u（guide %ux%u）→ 特征 %ux%u（%d%%）",
        targetPlacement == 1 ? "after" : "before",
        domainWidth,
        domainHeight,
        width,
        height,
        featureWidth,
        featureHeight,
        percent
    );

    ensureEncoder(device, texDesc);

    bool const stamps = ensureStamps(device);

    // --- NGX: the model module first (TRP order), the core as the fallback -----
    //
    // The engine already ran Init on the core, but the core's CreateFeature(0x12)
    // answered 0xBAD0000C ("OutOfDate") on 2026-10-21. TRP never goes through the
    // core for the feature: it loads the runtime module, calls the module's
    // Init_Ext (the plain Init in both model builds is a 0xBAD00001 stub) and
    // creates the feature with the module's own exports. Both orders are tried so
    // one run reports both return codes.
    HMODULE core = GetModuleHandleW(L"_nvngx.dll");
    if (!core) {
        core = GetModuleHandleW(L"nvngx.dll");
    }
    if (!core) {
        nrLog(2, "[nr] NGX core module is not loaded");
        device->Release();
        createStage.markFailed();
        return false;
    }
    NR_DEBUG("[nr] core module=%p", static_cast<void*>(core));

    // Shared application data path (NGX wants a writable directory here).
    wchar_t dataPath[MAX_PATH]{};
    GetTempPathW(MAX_PATH, dataPath);
    std::wstring dataDir = std::wstring(dataPath) + L"NeuroDragon";
    CreateDirectoryW(dataDir.c_str(), nullptr);
    dataDir += L"\\NGX";
    CreateDirectoryW(dataDir.c_str(), nullptr);

#ifdef TEST
    logFeatureRequirementsFrom(
        reinterpret_cast<void*>(GetProcAddress(core, "NVSDK_NGX_D3D12_GetFeatureRequirements")),
        device,
        dataDir.c_str(),
        "core"
    );
#endif

    // TRP owns the process' NGX session because it is the first (only) consumer,
    // so its runtime Init_Ext names the id the core was initialised with. Here the
    // engine owns the session; instead of re-initialising the core (which would
    // risk the engine's own DLSS feature), reuse the app id captured from the
    // engine's Init call - that is the id this core will accept.
    NR_DEBUG(
        "[nr] 引擎初始化上下文 appId=%#llx dataPath=%ls（0/空 表示没抓到）",
        static_cast<unsigned long long>(gEngineAppId),
        gEngineDataPath.empty() ? L"<none>" : gEngineDataPath.c_str()
    );

    // The core loads the NR model itself (2026-10-21, driver 617.42): the file
    // must be named nvngx_dlssnr.dll and sit in the application directory. Do not
    // copy it anywhere; when the core refused it (0xBAD0000B) it never opened the
    // file, so the runtime rung below loads that same file in place.
    HMODULE runtime = GetModuleHandleW(L"nvngx_dlssnr.dll");
    NR_DEBUG("[nr] runtime module=%p（由 core 自己从应用目录加载）", static_cast<void*>(runtime));

    // The runtime's caller check wants the module that calls into it to be an NGX
    // module, so it is fed the core's own path (NrModulePathHook.h). Resolved once
    // here, used only by the runtime rung.
    wchar_t            corePath[MAX_PATH]{};
    ::GetModuleFileNameW(core, corePath, MAX_PATH);
    std::wstring const corePathText(corePath);

    RuntimeApi runtimeApi{};
    RuntimeApi coreApi{};
    auto const coreCapabilities =
        reinterpret_cast<GetCapabilitiesFn>(GetProcAddress(core, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
    InitExtFn runtimeInitExt = reinterpret_cast<InitExtFn>(GetProcAddress(runtime, "NVSDK_NGX_D3D12_Init_Ext"));
    InitExtFn runtimeInit    = reinterpret_cast<InitExtFn>(GetProcAddress(runtime, "NVSDK_NGX_D3D12_Init"));
    // The runtime build exports no GetCapabilityParameters, so it borrows the
    // core's parameter object - the same mix TRP uses.
    runtimeApi.name   = "runtime";
    runtimeApi.module = runtime;
    runtimeApi.create = reinterpret_cast<CreateFeatureFn>(GetProcAddress(runtime, "NVSDK_NGX_D3D12_CreateFeature"));
    runtimeApi.evaluate =
        reinterpret_cast<EvaluateFeatureFn>(GetProcAddress(runtime, "NVSDK_NGX_D3D12_EvaluateFeature"));
    runtimeApi.capabilities = coreCapabilities;
    coreApi.name            = "core";
    coreApi.module          = core;
    coreApi.create          = reinterpret_cast<CreateFeatureFn>(createFeature);
    coreApi.evaluate        = reinterpret_cast<EvaluateFeatureFn>(evaluateFeature);
    coreApi.capabilities    = coreCapabilities;

    // Do NOT re-initialise the core: the engine owns the session, and calling
    // Init_ProjectID / Init_Ext on it crashes inside _nvngx.dll (2026-10-21,
    // read at 0x15). Everything below only *uses* the core.
    bool const sessionClaimed = false;

    void*     params  = nullptr;
    int const capsRet = coreCapabilities ? coreCapabilities(&params) : 0xBAD00001;
    if (capsRet != 1 || !params) {
        nrLog(2, "[nr] GetCapabilityParameters ret=0x%08X params=%p", static_cast<unsigned>(capsRet), params);
        device->Release();
        createStage.markFailed();
        return false;
    }
    if (engineParams) {
        bool const sameTable = *reinterpret_cast<void***>(params) == *reinterpret_cast<void***>(engineParams);
        // A different vtable is a real warning (the object we write is not the one
        // the engine writes through); equality is only worth a debug line.
        if (sameTable) {
            NR_DEBUG(
                "[nr] params vtable ours=%p engine=%p same=1",
                *reinterpret_cast<void**>(params),
                *reinterpret_cast<void**>(engineParams)
            );
        } else {
            nrLog(
                1,
                "[nr] params vtable ours=%p engine=%p same=0",
                *reinterpret_cast<void**>(params),
                *reinterpret_cast<void**>(engineParams)
            );
        }
    }

    paramSetU32(params, "CreationNodeMask", 1);
    paramSetU32(params, "VisibilityNodeMask", 1);
    paramSetU32(params, "PerfQualityValue", 2);
    // Network preset: 0 = the default model, 1 = the previous one. Read here only,
    // so a change needs a restart (docs/L 1.4 / P2).
    int const networkPreset = config::get().nr.networkPreset == 1 ? 1 : 0;
    paramSetI32(params, "DLSSNR.Hint.Render.Preset", networkPreset);
    // P2 probe (docs/L): the answer to "did the preset switch change the network?" is
    // only meaningful if the log says which preset the feature was created with.
    NR_DEBUG("[nr] create: networkPreset=%d (0=默认, 1=上一版)", networkPreset);
    paramSetF32(params, "DLSSNR.ScalingRatio", 1.0f);
    paramSetU32(params, "DLSSNR.Width", featureWidth);
    paramSetU32(params, "DLSSNR.Height", featureHeight);
    paramSetI32(params, "DLSSNR.Enabled", 1);
    unsigned const widthBack = paramGetU32(params, "DLSSNR.Width");
    if (widthBack == featureWidth) {
        NR_DEBUG("[nr] 参数往返 DLSSNR.Width=%u 期望=%u", widthBack, featureWidth);
    } else {
        nrLog(1, "[nr] 参数往返 DLSSNR.Width=%u 期望=%u", widthBack, featureWidth);
    }

    auto createWith = [&](RuntimeApi const& api, [[maybe_unused]] char const* tag) -> bool {
        if (!api.create || !api.evaluate) {
            NR_DEBUG("[nr] %s 不可用（create=%d eval=%d）", tag, api.create ? 1 : 0, api.evaluate ? 1 : 0);
            return false;
        }
        void* handle = nullptr;
        // The core loads the ~264 MB NR model inside this call, so the first
        // CreateFeature of a session can stall for seconds. The duration only feeds
        // the debug line: the creation step has one start/end pair and a nested pair
        // for the model load read like two separate steps (2026-10-23).
        auto const                    started = std::chrono::steady_clock::now();
        int const                     ret     = api.create(commandList, 0x12, params, &handle);
        bool const                    created = ret == 1 && handle != nullptr;
        [[maybe_unused]] double const ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        if (created) {
            gNr.params   = params;
            gNr.feature  = handle;
            gNr.create   = api.create;
            gNr.evaluate = api.evaluate;
            gNr.release  = reinterpret_cast<ReleaseFeatureFn>(
                api.module ? GetProcAddress(api.module, "NVSDK_NGX_D3D12_ReleaseFeature") : nullptr
            );
            if (!gNr.release) {
                gNr.release =
                    reinterpret_cast<ReleaseFeatureFn>(GetProcAddress(core, "NVSDK_NGX_D3D12_ReleaseFeature"));
            }
            gNr.created = true;
            // Info, not debug: "was a feature created at all, and through which API"
            // is the first question a log has to answer; the panel only says
            // "已配置 · 未创建" and the empty stage pair means nothing was attempted
            // (EXP-0117).
            neurodragon::log::write(0, "nr.info.created"_tr(featureWidth, featureHeight, tag));
            return true;
        }
        gNr.lastError = ret;
        NR_DEBUG(
            "[nr] %s CreateFeature(0x12) ret=0x%08X %s (%.0f ms)",
            tag,
            static_cast<unsigned>(ret),
            getReason(static_cast<std::uint32_t>(ret)).c_str(),
            ms
        );
        return false;
    };

    // Ladder, all in one run: TRP works without a core-side Init because it owns
    // the process' NGX session. Here the engine got there first, so the model may
    // need its own Init_Ext before it will create the feature. Only the final
    // failure is worth telling the user about; the per-rung codes are debug.
    if (createWith(coreApi, "core")) {
        device->Release();
        return true;
    }
    // The runtime rung needs two things the engine's session never provided: the
    // module itself (the core only opens the model when it accepts it) and the
    // caller-path hook.
    if (!runtime) {
        std::filesystem::path const modelPath = utils::applicationModelTarget();
        if (!modelPath.empty()) {
            ::SetLastError(0);
            runtime = ::LoadLibraryExW(
                modelPath.c_str(),
                nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
            );
            nrLog(
                0,
                "[nr] runtime 未加载：LoadLibraryExW(\"%ls\") -> %p err=%lu",
                modelPath.c_str(),
                static_cast<void*>(runtime),
                ::GetLastError()
            );
        }
        if (runtime) {
            runtimeApi.module   = runtime;
            runtimeApi.create   =
                reinterpret_cast<CreateFeatureFn>(GetProcAddress(runtime, "NVSDK_NGX_D3D12_CreateFeature"));
            runtimeApi.evaluate =
                reinterpret_cast<EvaluateFeatureFn>(GetProcAddress(runtime, "NVSDK_NGX_D3D12_EvaluateFeature"));
            runtimeInitExt = reinterpret_cast<InitExtFn>(GetProcAddress(runtime, "NVSDK_NGX_D3D12_Init_Ext"));
            runtimeInit    = reinterpret_cast<InitExtFn>(GetProcAddress(runtime, "NVSDK_NGX_D3D12_Init"));
        }
    }
    if (runtime) {
        // Without the hook the runtime answers 0xBAD00002 before it looks at the
        // device: the caller's module path is not an NGX module. It only affects
        // calls made *from inside* the runtime, and the core's own DLSS traffic
        // never goes through it.
        unsigned const slots = installModulePathHook(runtime, corePathText);
        nrLog(
            0,
            "[nr] module-path hook: %u slot(s) target=\"%ls\"",
            slots,
            corePathText.c_str()
        );
        if (corePathText.find(L"nvngx.dll") == std::wstring::npos) {
            nrLog(1, "[nr] core 路径不含 nvngx.dll：runtime 仍会以 0xBAD00002 拒绝");
        }
    }
    if (runtimeApi.create) {
#ifdef TEST
        logFeatureRequirementsFrom(
            reinterpret_cast<void*>(GetProcAddress(runtime, "NVSDK_NGX_D3D12_GetFeatureRequirements")),
            device,
            dataDir.c_str(),
            "runtime"
        );
#endif
        if (createWith(runtimeApi, "runtime/未Init")) {
            device->Release();
            return true;
        }
        if (runtimeInitExt) {
            unsigned long long const appId       = gEngineAppId ? gEngineAppId : kNrGenericCmsId;
            wchar_t const* const     appDataPath = gEngineDataPath.empty() ? dataDir.c_str() : gEngineDataPath.c_str();
            // TRP calls the plain Init first (a 0xBAD00001 stub in 310.x) and only
            // falls back to Init_Ext; keep the same order so a build that needs the
            // plain call is not skipped.
            if (runtimeInit) {
                [[maybe_unused]] int const plainRet =
                    runtimeInit(appId, appDataPath, device, kNrFeatureApiVersion, nullptr);
                NR_DEBUG("[nr] runtime Init(appId=%#llx) ret=0x%08X", static_cast<unsigned long long>(appId),
                         static_cast<unsigned>(plainRet));
            }
            [[maybe_unused]] int const initRet =
                runtimeInitExt(appId, appDataPath, device, kNrFeatureApiVersion, nullptr);
            NR_DEBUG(
                "[nr] runtime Init_Ext(appId=%#llx) ret=0x%08X",
                static_cast<unsigned long long>(appId),
                static_cast<unsigned>(initRet)
            );
            if (createWith(runtimeApi, "runtime/Init_Ext后")) {
                device->Release();
                return true;
            }
        }
    }
    device->Release();
    device = nullptr;
    // A scaled feature the runtime refuses must not take NR down for the whole
    // session (docs/L 2.1, fail-safe): remember the percentage, rebuild the parameter
    // object at 100% and try once more right here. The probe only calls nrCreate once,
    // so a "retry next frame" would never happen.
    if (percent < 100 && !gNr.scaleDisabled) {
        gNr.scaleDisabled = true;
        gNr.failedPercent = percent;
        featureExtent(domainWidth, domainHeight, 100, featureWidth, featureHeight); // now 100%
        gNr.width  = featureWidth;
        gNr.height = featureHeight;
        paramSetU32(params, "DLSSNR.Width", featureWidth);
        paramSetU32(params, "DLSSNR.Height", featureHeight);
        neurodragon::log::write(1, "nr.warn.scaleFailed"_tr(gNr.failedPercent));
        NR_DEBUG("[nr] 回落到 100%%：特征 %ux%u", featureWidth, featureHeight);
        if (createWith(coreApi, "core/回落100%")) {
            return true;
        }
    }
    // After placement is the new side (docs/N): a refused create must not leave NR
    // off for the session. Re-run the ladder with the domain = render size and the
    // before percentage; the textures already cover the larger domain.
    if (targetPlacement == 1) {
        gNr.afterFallback = true;
        nrLog(1, "[nr] placement=after 创建失败，回落到放大前（本会话）");
        neurodragon::log::write(1, "nr.warn.afterFallback"_tr());
        targetPlacement  = 0;
        domainWidth      = width;
        domainHeight     = height;
        int const fallbackPercent = featurePercent(0);
        featureExtent(domainWidth, domainHeight, fallbackPercent, featureWidth, featureHeight);
        gNr.placement    = 0;
        gNr.domainWidth  = domainWidth;
        gNr.domainHeight = domainHeight;
        gNr.width        = featureWidth;
        gNr.height       = featureHeight;
        paramSetU32(params, "DLSSNR.Width", featureWidth);
        paramSetU32(params, "DLSSNR.Height", featureHeight);
        NR_DEBUG("[nr] after 回落到 before：特征 %ux%u（%d%%）", featureWidth, featureHeight, fallbackPercent);
        // Use the same API ladder as the main path: some machines can only create
        // the feature through the runtime module, and a core-only retry would turn a
        // refused after placement into "NR is off for the whole session".
        auto createAnyApi = [&](char const* tag) -> bool {
            if (createWith(coreApi, tag)) {
                return true;
            }
            if (runtimeApi.create) {
                if (createWith(runtimeApi, "runtime/回落before")) {
                    return true;
                }
                if (runtimeInitExt && createWith(runtimeApi, "runtime/Init_Ext后/回落before")) {
                    return true;
                }
            }
            return false;
        };
        if (createAnyApi("core/回落before")) {
            return true;
        }
        if (fallbackPercent < 100 && !gNr.scaleDisabled) {
            gNr.scaleDisabled = true;
            gNr.failedPercent = fallbackPercent;
            featureExtent(domainWidth, domainHeight, 100, featureWidth, featureHeight);
            gNr.width  = featureWidth;
            gNr.height = featureHeight;
            paramSetU32(params, "DLSSNR.Width", featureWidth);
            paramSetU32(params, "DLSSNR.Height", featureHeight);
            if (createAnyApi("core/回落before-100%")) {
                return true;
            }
        }
    }
    modelNoteCreateFailure(static_cast<unsigned>(gNr.lastError));
    neurodragon::log::write(
        2,
        "nr.error.createFailed"_tr(
            static_cast<unsigned>(gNr.lastError),
            getReason(static_cast<std::uint32_t>(gNr.lastError))
        )
    );
    return false;
}

bool nrIsCreated() { return gNr.created; }

int nrPlacement() {
    if (gNr.created) {
        return gNr.placement == 1 ? 1 : 0;
    }
    return config::get().nr.placement == 1 ? 1 : 0;
}

bool nrAfterFallback() { return gNr.afterFallback; }

void nrSetGameQueue(void* queue) { gGameQueue = queue; }

bool nrEnsureRenderSize(
    void*    commandList,
    void*    color,
    unsigned guideWidth,
    unsigned guideHeight,
    void*    output,
    int      requestedPlacement
) {
    if (!gNr.created || !commandList || !color || !guideWidth || !guideHeight) {
        return false;
    }
    // The feature follows three things: the domain extent (render size before,
    // Output size after), the placement side, and the before input percentage.
    int targetPlacement = requestedPlacement == 1 && !gNr.afterFallback ? 1 : 0;
    auto*         colorRes  = static_cast<ID3D12Resource*>(color);
    D3D12_RESOURCE_DESC const colorDesc = colorRes->GetDesc();
    // Same clamp as nrCreate: the feature extent must fit inside the Color the
    // evaluator reads. When the parameter object briefly reports the unscaled size,
    // trusting it built a feature larger than the resource and every evaluate then
    // failed with 0xBAD00005 (EXP-0295).
    unsigned domainWidth  = guideWidth;
    unsigned domainHeight = guideHeight;
    if (colorDesc.Width && colorDesc.Width < domainWidth) {
        domainWidth = static_cast<unsigned>(colorDesc.Width);
    }
    if (colorDesc.Height && colorDesc.Height < domainHeight) {
        domainHeight = static_cast<unsigned>(colorDesc.Height);
    }
    if (targetPlacement == 1) {
        ResourceInfo const outInfo = output ? describe(output) : ResourceInfo{};
        if (!outInfo.width || !outInfo.height) {
            // No Output this frame. Already on the after side? Do not switch (and
            // rebuild twice when Output comes back): just skip recording this frame.
            // On the before side there is nothing to switch to; keep running before.
            if (gNr.placement == 1) {
                return false;
            }
            targetPlacement = 0;
        } else {
            domainWidth  = static_cast<unsigned>(outInfo.width);
            domainHeight = static_cast<unsigned>(outInfo.height);
            if (outInfo.format != static_cast<std::uint32_t>(DXGI_FORMAT_R16G16B16A16_FLOAT)) {
                // Same format contract as nrCreate: the composite binds Color as
                // RGBA16F, so a different Output format cannot be read correctly.
                nrLog(
                    1,
                    "[nr] placement=after: Output 格式 %u 不是 RGBA16F，回落到放大前（本会话）",
                    outInfo.format
                );
                neurodragon::log::write(1, "nr.warn.afterFallback"_tr());
                gNr.afterFallback = true;
                targetPlacement   = 0;
                domainWidth       = guideWidth;
                domainHeight      = guideHeight;
            }
        }
    }
    int const percent       = featurePercent(targetPlacement);
    unsigned  featureWidth  = 0;
    unsigned  featureHeight = 0;
    featureExtent(domainWidth, domainHeight, percent, featureWidth, featureHeight);

    // Guides and the engine render size are panel facts; keep them fresh even when
    // the feature does not need a rebuild.
    gNr.renderWidth  = guideWidth;
    gNr.renderHeight = guideHeight;

    ID3D12Device* device = nullptr;
    if (FAILED(colorRes->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) || !device) {
        return false;
    }
    D3D12_RESOURCE_DESC outDesc = colorDesc;
    if (targetPlacement == 1) {
        outDesc = static_cast<ID3D12Resource*>(output)->GetDesc();
    }
    // Only grow: a smaller extent is served by narrowing the subrects, and allocating
    // a full set of textures per downscale would cost ~90 MB at 1440p for nothing.
    D3D12_RESOURCE_DESC const texDesc = outDesc.Width > colorDesc.Width || outDesc.Height > colorDesc.Height
                                            ? outDesc
                                            : colorDesc;
    bool const placementChange = targetPlacement != gNr.placement;
    bool const extentChange    = featureWidth != gNr.width || featureHeight != gNr.height;
    bool const needTextures    = !gNr.output || texDesc.Width > gNr.texWidth || texDesc.Height > gNr.texHeight;
    if (placementChange || extentChange || needTextures) {
        // Which extents disagree is the whole question when EvaluateFeature then
        // answers 0xBAD00005: the domain comes from the parameter object, while the
        // evaluator reads the resource. Print both sides of that comparison.
        NR_DEBUG(
            "[nr] rebuild size: placement=%d colorDesc=%llux%llu fmt=%u outDesc=%llux%llu params=%ux%u "
            "paramsOut=%ux%u feature=%ux%u current=%ux%u tex=%llux%llu",
            targetPlacement,
            static_cast<unsigned long long>(colorDesc.Width),
            static_cast<unsigned long long>(colorDesc.Height),
            static_cast<unsigned>(colorDesc.Format),
            static_cast<unsigned long long>(outDesc.Width),
            static_cast<unsigned long long>(outDesc.Height),
            paramGetU32(const_cast<void*>(gNr.params), "Width"),
            paramGetU32(const_cast<void*>(gNr.params), "Height"),
            paramGetU32(const_cast<void*>(gNr.params), "OutWidth"),
            paramGetU32(const_cast<void*>(gNr.params), "OutHeight"),
            featureWidth,
            featureHeight,
            gNr.width,
            gNr.height,
            static_cast<unsigned long long>(texDesc.Width),
            static_cast<unsigned long long>(texDesc.Height)
        );
    }
    if (!placementChange && !extentChange && !needTextures) {
        gNr.domainWidth  = domainWidth;
        gNr.domainHeight = domainHeight;
        device->Release();
        return true;
    }
    if (featureWidth == gNr.failedWidth && featureHeight == gNr.failedHeight
        && gNr.failedPlacement == targetPlacement) {
        device->Release();
        // A refused *switch* must keep the feature that already works on the old
        // side (and not retry every frame); a refused extent still skips NR for
        // that size, which is the pre-existing behaviour.
        return placementChange;
    }
    if (gNr.rebuilds >= kMaxRebuilds) {
        if (!gNr.rebuildLimitLogged) {
            gNr.rebuildLimitLogged = true;
            neurodragon::log::write(1, "nr.warn.rebuildLimit"_tr(gNr.rebuilds));
        }
        device->Release();
        return false;
    }
    // evalCount only advances on a *successful* evaluate, so a feature that fails
    // every frame would freeze this throttle forever and never allow the rebuild
    // that could fix it (EXP-0295). Growing evalFailures re-opens it.
    bool const failing = gNr.evalFailures > gNr.failuresAtRebuild;
    if (!placementChange && !failing && gNr.rebuilds > 0
        && gNr.evalCount - gNr.lastRebuildEval < kMinEvalsBetweenRebuilds) {
        device->Release();
        // Defer only the rebuild. Refusing to record would also stop evalCount, so the
        // throttle could never expire and NR stayed on "created, waiting" forever.
        return true;
    }

    ID3D12Resource* newOutput  = nullptr;
    ID3D12Resource* newEncoded = nullptr;
    ID3D12Resource* newDecoded = nullptr;
    if (needTextures) {
        bool ok = SUCCEEDED(createColorSizedTexture(device, texDesc, &newOutput));
        if (ok) {
            ok = SUCCEEDED(createColorSizedTexture(device, texDesc, &newEncoded));
        }
        if (ok) {
            ok = SUCCEEDED(createColorSizedTexture(device, texDesc, &newDecoded));
        }
        if (!ok) {
            nrLog(2, "[nr] 重建 %ux%u：纹理创建失败，保持 %ux%u", featureWidth, featureHeight, gNr.width, gNr.height);
            for (ID3D12Resource* resource : {newOutput, newEncoded, newDecoded}) {
                if (resource) {
                    resource->Release(); // never bound to a command list, safe to drop
                }
            }
            device->Release();
            gNr.failedWidth     = featureWidth;
            gNr.failedHeight    = featureHeight;
            gNr.failedPlacement = targetPlacement;
            return false;
        }
    }

    // Create before releasing. Releasing the last feature makes the driver unload the
    // 264 MB model, so the replacement has to exist first or every resize/placement
    // switch costs a model reload.
    void* handle = nullptr;
    int   ret    = 0;
    auto  createOne = [&](unsigned width, unsigned height) {
        paramSetU32(gNr.params, "DLSSNR.Width", width);
        paramSetU32(gNr.params, "DLSSNR.Height", height);
        void* created = nullptr;
        ret           = gNr.create(commandList, 0x12, gNr.params, &created);
        if (ret == 1 && created) {
            handle = created;
            return true;
        }
        gNr.lastError = ret;
        return false;
    };
    int  effectivePlacement = targetPlacement;
    bool created            = createOne(featureWidth, featureHeight);
    if (!created && effectivePlacement == 1) {
        // The after side was refused (docs/N): fall back to before for this session.
        gNr.afterFallback = true;
        nrLog(1, "[nr] 重建 after 失败，回落到放大前（本会话）");
        neurodragon::log::write(1, "nr.warn.afterFallback"_tr());
        effectivePlacement = 0;
        domainWidth        = guideWidth;
        domainHeight       = guideHeight;
        int const fallbackPercent = featurePercent(0);
        featureExtent(domainWidth, domainHeight, fallbackPercent, featureWidth, featureHeight);
        created = createOne(featureWidth, featureHeight);
        if (!created && fallbackPercent < 100) {
            gNr.scaleDisabled = true;
            gNr.failedPercent = fallbackPercent;
            featureExtent(domainWidth, domainHeight, 100, featureWidth, featureHeight);
            created = createOne(featureWidth, featureHeight);
        }
    }
    if (!created) {
        neurodragon::log::write(
            1,
            "nr.warn.rebuildFailed"_tr(
                static_cast<unsigned>(ret),
                getReason(static_cast<std::uint32_t>(ret)),
                featureWidth,
                featureHeight
            )
        );
        for (ID3D12Resource* resource : {newOutput, newEncoded, newDecoded}) {
            if (resource) {
                resource->Release();
            }
        }
        device->Release();
        gNr.failedWidth     = featureWidth;
        gNr.failedHeight    = featureHeight;
        // Record the *requested* side, not the fallback side: after a refused after
        // switch the next frame asks for before (afterFallback) and must not match
        // this key and skip NR.
        gNr.failedPlacement = targetPlacement;
        if (placementChange) {
            // Keep the old feature (still alive on the old side) instead of leaving
            // NR off: a refused positioning switch is not an NR failure. The failed
            // key above stops this exact switch from being retried every frame.
            if (targetPlacement == 1) {
                gNr.afterFallback = true;
            }
            NR_DEBUG(
                "[nr] placement 切换失败：保持 %s（%ux%u，域 %ux%u）",
                gNr.placement == 1 ? "after" : "before",
                gNr.width,
                gNr.height,
                gNr.domainWidth,
                gNr.domainHeight
            );
            return true;
        }
        // A refused scaled extent (docs/L 2.1): fall back to 100% for this session
        // instead of retrying the same size and leaving NR off. Clearing the failed
        // key lets the next frame rebuild at the native extent.
        if (effectivePlacement == 0 && percent < 100 && !gNr.scaleDisabled) {
            gNr.scaleDisabled = true;
            gNr.failedPercent = percent;
            gNr.failedWidth   = 0;
            gNr.failedHeight  = 0;
            neurodragon::log::write(1, "nr.warn.scaleFailed"_tr(percent));
        }
        return false;
    }

    [[maybe_unused]] unsigned const oldWidth  = gNr.width;
    [[maybe_unused]] unsigned const oldHeight = gNr.height;
    // A rebuild can replace gDecodedColor, and the engine's parameter object may
    // still be pointed at it (docs/L 1.5). Hand the engine's own Color back before
    // the old texture retires, or the next EvaluateFeature reads a dead resource.
    if (placementChange || needTextures) {
        nrRestoreEngineColor(gSwapParams, gEngineColor);
    }
    retire(
        gNr.feature,
        needTextures ? gNr.output : nullptr,
        needTextures ? gEncodedColor : nullptr,
        needTextures ? gDecodedColor : nullptr
    );
    if (needTextures) {
        gNr.output    = newOutput;
        gEncodedColor = newEncoded;
        gDecodedColor = newDecoded;
        gNr.texWidth  = static_cast<unsigned>(texDesc.Width);
        gNr.texHeight = static_cast<unsigned>(texDesc.Height);
        // Fresh resources start in COMMON, so every "was a shader resource" flag
        // that the transition helpers rely on has to be cleared.
        gNr.outputWasSrv = false;
        gEncodedIsSrv    = false;
        gDecodedIsSrv    = false;
    }
    gNr.feature                  = handle;
    gNr.placement                = effectivePlacement;
    gNr.domainWidth              = domainWidth;
    gNr.domainHeight             = domainHeight;
    gNr.width                    = featureWidth;
    gNr.height                   = featureHeight;
    gNr.resourceRoundtripChecked = false;
    gNr.engineOutputWidth        = 0; // re-measured from the next frame's Output
    gNr.engineOutputHeight       = 0;
    gCompositeRamp               = 0; // no history yet: fade the new feature in
    gExposureValid               = false; // snap the white point on the new feature
    // A new render size / placement means a new engine frame graph and a new engine
    // Color: forget the old hand-back target instead of restoring a retired resource.
    gEngineColor   = nullptr;
    gSwapParams    = nullptr;
    gColorSwapped  = false;
    ++gNr.rebuilds;
    gNr.lastRebuildEval   = gNr.evalCount;
    gNr.failuresAtRebuild = gNr.evalFailures;
    // Diagnostic builds only: a resolution change is routine once NR follows the
    // engine's render size, so the release log stays quiet (the panel's rebuild
    // counter is the user-visible trace).
    NR_DEBUG(
        "[nr] 特征 %ux%u → %ux%u（placement %s，域 %ux%u，guide %ux%u，%d%%，第 %u 次重建）",
        oldWidth,
        oldHeight,
        featureWidth,
        featureHeight,
        effectivePlacement == 1 ? "after" : "before",
        domainWidth,
        domainHeight,
        guideWidth,
        guideHeight,
        percent,
        gNr.rebuilds
    );
    // Try to free the replaced objects now; if the queue is unknown they stay alive
    // and the next rebuild tries again.
    releaseRetired(device);
    device->Release();
    return true;
}

void nrShutdown() {
    // Teardown on this path is what killed Windows (bugcheck 0x6
    // when the game exited with the composite active): releasing the NGX feature (which
    // unloads the 264 MB model inside the driver) and our textures/PSO/heap while
    // the GPU may still be executing command lists that reference them is a
    // use-after-free on the GPU. Objects are deliberately leaked instead - the
    // process is either exiting or the mod stays PINned anyway, and leaking a few
    // hundred MB once is strictly better than taking the machine down.
    // No color hand-back here: this path runs on the disable thread while the render
    // thread may still be evaluating, and the target may already have been retired by
    // the VV pipeline's release (EXP-0085: handing back colorHalf after vv::sr::release
    // left a released pointer in the parameter object and the next DLSS evaluate
    // crashed inside nvwgf2umx). The process is exiting; the NR-owned composite stays
    // alive (deliberately leaked) and nothing reads it after this point.
    gNr.shutdown = true;
    gNr.created  = false; // hooks pass through from here on
    NR_DEBUG("[nr] 退出：保留 GPU 对象与 feature（不 Release，避免驱动在退出时崩溃）");
}

void nrPublishEngineFrame(unsigned renderWidth, unsigned renderHeight, void* output) {
    if (renderWidth && renderHeight) {
        gEngineFrame.renderWidth  = renderWidth;
        gEngineFrame.renderHeight = renderHeight;
    }
    if (output && output != gEngineFrame.output) {
        // The engine's upscale target is stable per frame-graph generation, so the
        // description is only taken when the pointer changes (a resize).
        ResourceInfo const info = describe(output);
        if (info.width && info.height) {
            gEngineFrame.output       = output;
            gEngineFrame.outputWidth  = static_cast<unsigned>(info.width);
            gEngineFrame.outputHeight = static_cast<unsigned>(info.height);
        }
    }
}

void nrUnload() {
    if (!gNr.created && !gNr.attempted) {
        return;
    }
    // Before the textures retire: the engine's parameter object may still hand out our
    // decoded colour, and after this call it would be a released resource.
    nrRestoreEngineColor(gSwapParams, gEngineColor);
    ID3D12Device* device = nullptr;
    if (gNr.output && FAILED(gNr.output->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device)))) {
        device = nullptr;
    }
    // Retire instead of releasing in place: the GPU may still be reading these, and
    // the retired list is released after a fence. If the queue is unknown they stay
    // in that list for a later attempt rather than risking a driver fault.
    retire(gNr.feature, gNr.output, gEncodedColor, gDecodedColor);
    if (device) {
        releaseRetired(device);
        device->Release();
    }
    // The runtime's import table goes back to kernel32: the hook exists only so the
    // runtime accepts our calls, and a mod reload must not inherit a patched IAT.
    restoreModulePathHook();

    // Logically off either way: nothing below evaluates or swaps again until the
    // feature is enabled and nrCreate runs afresh.
    gNr.feature                  = nullptr;
    gNr.output                   = nullptr;
    gNr.created                  = false;
    gNr.attempted                = false; // re-arm creation for the next enable
    gNr.width                    = 0;
    gNr.height                   = 0;
    gNr.domainWidth              = 0;
    gNr.domainHeight             = 0;
    gNr.placement                = -1;
    gNr.afterFallback            = false;
    gNr.failedPlacement          = -1;
    gNr.texWidth                 = 0;
    gNr.texHeight                = 0;
    gNr.outputWasSrv             = false;
    gNr.resourceRoundtripChecked = false;
    gNr.rebuilds                 = 0;
    gNr.lastRebuildEval          = 0;
    gNr.failedWidth              = 0;
    gNr.failedHeight             = 0;
    gNr.rebuildLimitLogged       = false;
    gNr.engineOutputWidth        = 0;
    gNr.engineOutputHeight       = 0;
    gCompositeRamp               = 0;
    gExposureValid               = false;
    gEncodedColor                = nullptr;
    gDecodedColor                = nullptr;
    gEncodedIsSrv                = false;
    gDecodedIsSrv                = false;
    NR_DEBUG("[nr] 已卸载：feature 与纹理退役，模型随最后一个 feature 离开驱动");
    // The user asked for it explicitly ("保存为默认" with NR off): say that it happened.
    neurodragon::log::write(0, "nr.info.unloaded"_tr());
}


void nrRequestUnload() { gUnloadRequested.store(true, std::memory_order_release); }

bool nrTakeUnloadRequest() { return gUnloadRequested.exchange(false, std::memory_order_acq_rel); }

#ifdef TEST
void* nrFedResource() { return gFedResource; }

void* nrOutputResource() { return gNr.output; }

int nrFedDomain() { return gFedDomain; }

void* nrEncodedColorResource() { return gEncodedColor; }

bool nrParamLogEnabled() { return config::get().nr.paramLog != 0; }
#endif

#ifdef TEST
bool nrFedExtent(unsigned* width, unsigned* height, unsigned* format) {
    bool const fed = gFedWidth != 0 && gFedHeight != 0;
    if (width) {
        *width = gFedWidth;
    }
    if (height) {
        *height = gFedHeight;
    }
    if (format) {
        *format = gFedFormat;
    }
    return fed;
}
#endif

// NR composites on every in-world frame: the old "evaluate only" mode is gone, so the
// probe no longer needs a window schedule to decide when the picture updates.
bool nrReplaceContinuous() { return true; }

void nrSetBypass(bool bypass) { gBypass.store(bypass, std::memory_order_relaxed); }

bool nrBypass() { return gBypass.load(std::memory_order_relaxed); }

} // namespace neurodragon::nr
