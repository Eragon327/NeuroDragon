#include "neurodragon/fg/Streamline.h"

#include "neurodragon/fg/streamline-sdk/sl.h"
#include "neurodragon/fg/streamline-sdk/sl_dlss_g.h"
#include "neurodragon/fg/streamline-sdk/sl_pcl.h"
#include "neurodragon/fg/streamline-sdk/sl_reflex.h"
#include "neurodragon/probe/CrashProbe.h"
#include "neurodragon/utils/Utils.h"

#include <Windows.h>

// The engine headers (utils/Utils.h -> mc) stub three d3d12 structs; rename the
// d3d12.h copies so both can live in one TU (same trick as ui/Overlay.cpp).
#define D3D12_FEATURE_DATA_D3D12_OPTIONS D3D12_FEATURE_DATA_D3D12_OPTIONS_LEGACY
#define D3D12_FEATURE_DATA_ARCHITECTURE  D3D12_FEATURE_DATA_ARCHITECTURE_LEGACY
#define D3D12_RAYTRACING_GEOMETRY_DESC   D3D12_RAYTRACING_GEOMETRY_DESC_LEGACY
#include <d3d12.h>
#undef D3D12_FEATURE_DATA_D3D12_OPTIONS
#undef D3D12_FEATURE_DATA_ARCHITECTURE
#undef D3D12_RAYTRACING_GEOMETRY_DESC

#include <softpub.h>
#include <wintrust.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

namespace neurodragon::fg::streamline {
namespace {

#ifdef TEST
// Diagnostics build only: NEURODRAGON_FG_DEVICE_LOST=1 makes the first flip behave as
// if the device had been removed. The real trigger (TDR / Win+Ctrl+Shift+B) cannot be
// produced from a smoke run, and the fallback must be exercised before asking the user
// to reset their display driver. Release compiles this out.
bool forcedDeviceLoss() {
    wchar_t text[8]{};
    DWORD const length = ::GetEnvironmentVariableW(L"NEURODRAGON_FG_DEVICE_LOST", text, 8);
    return length != 0 && length < 8 && text[0] == L'1';
}
#endif

struct State {
    HMODULE                        module{};
    PFun_slInit*                   init{};
    PFun_slShutdown*               shutdown{};
    PFun_slIsFeatureLoaded*        isLoaded{};
    PFun_slIsFeatureSupported*     isSupported{}; ///< optional; names an adapter/OS/HAGS refusal
    PFun_slGetFeatureVersion*      featureVersion{};
    PFun_slGetFeatureRequirements* featureRequirements{};
    PFun_slUpgradeInterface*       upgrade{};
    PFun_slGetNativeInterface*     getNative{};
    PFun_slSetD3DDevice*           setDevice{};
    PFun_slSetFeatureLoaded*       setFeatureLoaded{};
    PFun_slGetFeatureFunction*     getFeatureFunction{};
    PFun_slDLSSGSetOptions*        dlssgSetOptions{};
    PFun_slDLSSGGetState*          dlssgGetState{};
    PFun_slReflexSetOptions*       reflexSetOptions{};
    PFun_slReflexSleep*            reflexSleep{};
    PFun_slPCLSetMarker*           pclSetMarker{};
    PFun_slGetNewFrameToken*       newFrameToken{};
    PFun_slSetConstants*           setConstants{};
    PFun_slSetTagForFrame*         setTagForFrame{};
    std::vector<sl::Feature>       features{sl::kFeatureReflex, sl::kFeaturePCL, sl::kFeatureDLSS_G};
    std::vector<std::wstring>      paths;
    std::vector<wchar_t const*>    pathPtrs;
    std::wstring                   logDir;
    bool                           ready{};
    bool                           attempted{};
    bool                           deviceSet{};
    int                            dlssgMode{-1}; ///< last accepted DLSSGMode; -1 = not established
    int                            dlssgFrames{-1}; ///< last accepted numFramesToGenerate
    bool                           dlssgRunAccepted{};
    std::atomic<void*>             pendingDevice{}; ///< last game device, kept alive so the reason query is safe
    std::atomic<bool>              deviceLost{};    ///< a failed removed reason latched FG off
};

State g;
std::atomic<unsigned> gMaxMultiplier{};
std::atomic<unsigned> gActiveMultiplier{2};
std::atomic<bool>     gDlssgAccepted{};
// Panel read-back (2026-12-07 audit): what actually happened, not what was requested.
std::atomic<unsigned> gUnavailable{static_cast<unsigned>(Unavailable::NotStarted)};
std::atomic<int>      gUnavailableCode{};
std::atomic<int>      gReflexMode{};
std::atomic<Support>  gVsyncSupport{Support::Unknown};
std::atomic<Support>  gReflexSupport{Support::Unknown};
std::atomic<unsigned> gPresented{};
std::atomic<unsigned> gStatusFlags{};
std::atomic<unsigned> gTransition{};
std::atomic<int>      gTransitionCode{};

void setUnavailable(Unavailable reason, int code = 0) {
    gUnavailableCode.store(code, std::memory_order_relaxed);
    gUnavailable.store(static_cast<unsigned>(reason), std::memory_order_release);
}

// slInit / slIsFeatureSupported report an unsupported system through these codes; they
// deserve their own reason because the player can act on them (driver, HAGS, OS).
bool systemRefusal(sl::Result result) {
    switch (result) {
    case sl::Result::eErrorDriverOutOfDate:
    case sl::Result::eErrorOSOutOfDate:
    case sl::Result::eErrorOSDisabledHWS:
    case sl::Result::eErrorNoSupportedAdapterFound:
    case sl::Result::eErrorAdapterNotSupported:
    case sl::Result::eErrorFeatureNotSupported:
        return true;
    default:
        return false;
    }
}

void logMessage(sl::LogType type, char const* msg) {
    ND_DEBUG("[sl] lv={} {}", static_cast<int>(type), msg ? msg : "");
}

void publishState(sl::DLSSGState const& state, sl::DLSSGOptions const&) {
    gVsyncSupport.store(
        state.bIsVsyncSupportAvailable == sl::Boolean::eTrue ? Support::Yes : Support::No,
        std::memory_order_relaxed
    );
    if (state.numFramesToGenerateMax) {
        unsigned const max = state.numFramesToGenerateMax + 1;
        gMaxMultiplier.store(max > 6 ? 6 : max, std::memory_order_relaxed);
    }
    // This runtime's options readback can stay at frames=1 after a multiplier change.
    // The accepted setOptions value is the only reliable active-multiplier source.
}

bool verifySignature(std::wstring const& path) {
    // Loaded dynamically for the same reason slInit is deferred: a new static import
    // in a DLL that LeviLamina loads is one more thing that can deadlock under the
    // loader lock. wintrust is only needed on the first factory call.
    using WinVerifyTrustFn = LONG(WINAPI*)(HWND, GUID*, LPVOID);
    HMODULE const wintrust = ::LoadLibraryW(L"wintrust.dll");
    if (!wintrust) {
        ND_DEBUG("[fg] streamline: wintrust.dll not available");
        return false;
    }
    auto const verify = reinterpret_cast<WinVerifyTrustFn>(::GetProcAddress(wintrust, "WinVerifyTrust"));
    if (!verify) {
        ND_DEBUG("[fg] streamline: WinVerifyTrust export missing");
        return false;
    }

    WINTRUST_FILE_INFO file{};
    file.cbStruct       = sizeof(file);
    file.pcwszFilePath  = path.c_str();

    WINTRUST_DATA data{};
    data.cbStruct            = sizeof(data);
    data.dwUIChoice          = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice       = WTD_CHOICE_FILE;
    data.pFile               = &file;
    data.dwStateAction       = WTD_STATEACTION_VERIFY;

    GUID        action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    LONG const  status = verify(nullptr, &action, &data);
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    verify(nullptr, &action, &data);

    ND_DEBUG(
        "[fg] streamline: signature {} status=0x{:08x}",
        std::string(path.begin(), path.end()),
        static_cast<unsigned>(status)
    );
    return status == ERROR_SUCCESS;
}

std::wstring findNvngxDirectory() {
    wchar_t systemDir[MAX_PATH]{};
    if (!::GetSystemDirectoryW(systemDir, MAX_PATH)) {
        return {};
    }
    std::wstring const base    = systemDir;
    std::wstring const pattern = base + L"\\DriverStore\\FileRepository\\nv*.inf_amd64_*";

    WIN32_FIND_DATAW data{};
    HANDLE const     find = ::FindFirstFileW(pattern.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return {};
    }
    std::wstring best;
    FILETIME     bestTime{};
    do {
        std::wstring const dir  = base + L"\\DriverStore\\FileRepository\\" + data.cFileName;
        std::wstring const file = dir + L"\\nvngx_dlssg.dll";
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!::GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &info)) {
            continue;
        }
        if (best.empty() || ::CompareFileTime(&info.ftLastWriteTime, &bestTime) > 0) {
            best     = dir;
            bestTime = info.ftLastWriteTime;
        }
    } while (::FindNextFileW(find, &data));
    ::FindClose(find);
    return best;
}

template <class T>
bool resolve(char const* name, T& out) {
    out = reinterpret_cast<T>(::GetProcAddress(g.module, name));
    if (!out) {
        ND_DEBUG("[fg] streamline: missing export {}", name);
        return false;
    }
    return true;
}

} // namespace

bool init(std::wstring const& modDir) {
    if (g.ready) {
        return true;
    }
    if (g.attempted) {
        return false;
    }
    g.attempted = true;
    ND_DEBUG("[fg] streamline: init attempt");

    // getModDir() is relative ("./mods/NeuroDragon"); LoadLibraryEx with
    // LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR rejects relative paths with error 87.
    std::filesystem::path modPath(modDir);
    std::error_code       pathError;
    if (modPath.is_relative()) {
        modPath = std::filesystem::absolute(modPath, pathError);
    }
    std::wstring const modRoot = modPath.wstring();
    std::wstring const runtime = modRoot + L"\\fg-runtime";
    std::wstring const interposer = runtime + L"\\sl.interposer.dll";
    if (::GetFileAttributesW(interposer.c_str()) == INVALID_FILE_ATTRIBUTES) {
        // Release needs a reason line: without this the panel only ever says "未接入"
        // and nothing in the log says the runtime directory is missing (EXP-0251).
        utils::logger().warn("[fg] streamline: runtime not found at {}", std::string(runtime.begin(), runtime.end()));
        setUnavailable(Unavailable::RuntimeMissing);
        return false;
    }
    if (!verifySignature(interposer)) {
        utils::logger().warn("[fg] streamline: refusing to load an unsigned sl.interposer.dll");
        setUnavailable(Unavailable::Unsigned);
        return false;
    }

    ::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_USER_DIRS);
    ::SetDllDirectoryW(runtime.c_str());
    ::AddDllDirectory(runtime.c_str());

    g.module = ::LoadLibraryExW(
        interposer.c_str(),
        nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_USER_DIRS | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
    );
    if (!g.module) {
        DWORD const error = ::GetLastError();
        utils::logger().warn("[fg] streamline: LoadLibrary failed {}", error);
        setUnavailable(Unavailable::LoadFailed, static_cast<int>(error));
        return false;
    }
    if (!resolve("slInit", g.init) || !resolve("slShutdown", g.shutdown)
        || !resolve("slIsFeatureLoaded", g.isLoaded) || !resolve("slGetFeatureVersion", g.featureVersion)
        || !resolve("slGetFeatureRequirements", g.featureRequirements)
        || !resolve("slUpgradeInterface", g.upgrade) || !resolve("slGetNativeInterface", g.getNative)
        || !resolve("slSetD3DDevice", g.setDevice) || !resolve("slSetFeatureLoaded", g.setFeatureLoaded)
        || !resolve("slGetFeatureFunction", g.getFeatureFunction)) {
        utils::logger().warn("[fg] streamline: a required export is missing from sl.interposer.dll");
        setUnavailable(Unavailable::ExportMissing);
        return false;
    }
    // F2's three per-frame exports are core ones, so they can be resolved before the
    // device exists; a missing one leaves frameFunctions() false and the marker off.
    if (!resolve("slGetNewFrameToken", g.newFrameToken) || !resolve("slSetConstants", g.setConstants)
        || !resolve("slSetTagForFrame", g.setTagForFrame)) {
        g.newFrameToken = nullptr;
        g.setConstants   = nullptr;
        g.setTagForFrame = nullptr;
    }
    resolve("slIsFeatureSupported", g.isSupported); // optional: only sharpens the reason

    g.paths.push_back(runtime);
    std::wstring const gameDir = utils::applicationDirectory();
    if (!gameDir.empty()) {
        g.paths.push_back(gameDir);
        ND_DEBUG("[fg] streamline: shared NGX search {}", std::string(gameDir.begin(), gameDir.end()));
    }
    std::wstring const driver = findNvngxDirectory();
    if (!driver.empty()) {
        g.paths.push_back(driver);
        ND_DEBUG("[fg] streamline: nvngx search {}", std::string(driver.begin(), driver.end()));
    }
    for (auto const& path : g.paths) {
        g.pathPtrs.push_back(path.c_str());
    }

    g.logDir = modRoot + L"\\logs";
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(g.logDir), error);

    sl::Preferences pref{};
    pref.flags            = sl::PreferenceFlags::eUseManualHooking
                          | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    pref.logLevel          = sl::LogLevel::eVerbose;
    pref.pathsToPlugins    = g.pathPtrs.data();
    pref.numPathsToPlugins = static_cast<uint32_t>(g.pathPtrs.size());
    pref.pathToLogsAndData = g.logDir.c_str();
    pref.logMessageCallback = &logMessage;
    pref.featuresToLoad    = g.features.data();
    pref.numFeaturesToLoad = static_cast<uint32_t>(g.features.size());
    pref.engine            = sl::EngineType::eCustom;
    pref.engineVersion     = "0.1.0-neurodragon-fg";
    pref.projectId         = "a0f57b54-1daf-4934-90ae-c4035c19df04";
    pref.renderAPI         = sl::RenderAPI::eD3D12;

    sl::Result const result = g.init(pref, sl::kSDKVersion);
    utils::logger().info(
        "[fg] streamline: init result={} runtime={}",
        static_cast<int>(result),
        std::string(runtime.begin(), runtime.end())
    );
    if (result != sl::Result::eOk) {
        setUnavailable(systemRefusal(result) ? Unavailable::Unsupported : Unavailable::InitFailed, static_cast<int>(result));
        return false;
    }

    bool       loaded     = false;
    sl::Result loadResult = g.isLoaded(sl::kFeatureDLSS_G, loaded);
    ND_DEBUG(
        "[fg] streamline: DLSS_G loaded={} result={} (feature load deferred until the device exists)",
        loaded ? 1 : 0,
        static_cast<int>(loadResult)
    );

    g.ready = true;
    if (void* const pending = g.pendingDevice.load(std::memory_order_acquire)) {
        ensureDevice(pending);
    }
    return g.ready;
}

bool upgradeFactory(void** factory) {
    if (!g.ready || !g.upgrade || !factory || !*factory) {
        return false;
    }
    void* const       before  = *factory;
    sl::Result const  result  = g.upgrade(factory);
    ND_DEBUG(
        "[fg] streamline: slUpgradeInterface 0x{:x} -> 0x{:x} result={}",
        reinterpret_cast<std::uintptr_t>(before),
        reinterpret_cast<std::uintptr_t>(*factory),
        static_cast<int>(result)
    );
    return result == sl::Result::eOk && *factory;
}

bool upgradeDevice(void** device) {
    if (!g.ready || !g.upgrade || !device || !*device) {
        return false;
    }
    void* const      native = *device;
    sl::Result const result = g.upgrade(device);
    ND_DEBUG(
        "[fg] streamline: slUpgradeInterface device 0x{:x} -> 0x{:x} result={}",
        reinterpret_cast<std::uintptr_t>(native),
        reinterpret_cast<std::uintptr_t>(*device),
        static_cast<int>(result)
    );
    return result == sl::Result::eOk && *device;
}

void* nativeInterface(void* proxy) {
    if (!proxy || !g.getNative) {
        return proxy;
    }
    void* native = nullptr;
    sl::Result const result = g.getNative(proxy, &native);
    if (result != sl::Result::eOk || !native) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true, std::memory_order_relaxed)) {
            ND_DEBUG("[fg] streamline: slGetNativeInterface failed ({})", static_cast<int>(result));
        }
        return proxy;
    }
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true, std::memory_order_relaxed)) {
        ND_DEBUG(
            "[fg] streamline: native swapchain 0x{:x} <- proxy 0x{:x}",
            reinterpret_cast<std::uintptr_t>(native),
            reinterpret_cast<std::uintptr_t>(proxy)
        );
    }
    return native;
}

bool ensureDevice(void* device) {
    if (g.deviceLost.load(std::memory_order_acquire)) {
        // A device that reported a removed reason cannot take new work, and a rebuild
        // does not make the old Streamline device state valid again.
        return false;
    }
    if (!g.ready || !g.setDevice || !device) {
        return false;
    }
    if (g.deviceSet) {
        return true;
    }
    sl::Result const result = g.setDevice(device);
    ND_DEBUG(
        "[fg] streamline: slSetD3DDevice 0x{:x} result={}",
        reinterpret_cast<std::uintptr_t>(device),
        static_cast<int>(result)
    );
    g.deviceSet = result == sl::Result::eOk;
    if (!g.deviceSet) {
        setUnavailable(Unavailable::DeviceFailed, static_cast<int>(result));
        // slSetD3DDevice failing keeps DLSS-G unloaded; say so in release.
        utils::logger().warn(
            "[fg] streamline: slSetD3DDevice failed result={} device=0x{:x}",
            static_cast<int>(result),
            reinterpret_cast<std::uintptr_t>(device)
        );
    }
    if (g.deviceSet && g.getFeatureFunction && !g.pclSetMarker) {
        // DLSS-G matches common constants to the presented frame through the PCL
        // PresentStart/PresentEnd markers; without them every present reports the
        // constants as missing (EXP-0190). PCL is loaded by default and only needs
        // the device, unlike the DLSS-G feature functions below.
        void* pclSetMarkerFn = nullptr;
        sl::Result const pclResolve =
            g.getFeatureFunction(sl::kFeaturePCL, "slPCLSetMarker", pclSetMarkerFn);
        if (pclResolve == sl::Result::eOk && pclSetMarkerFn) {
            g.pclSetMarker = reinterpret_cast<PFun_slPCLSetMarker*>(pclSetMarkerFn);
        } else {
            ND_DEBUG(
                "[fg] streamline: PCL slPCLSetMarker unavailable result={}",
                static_cast<int>(pclResolve)
            );
        }
    }
    if (g.deviceSet && g.getFeatureFunction && !g.reflexSleep) {
        // Reflex LowLatency uses one slReflexSleep call per presented frame (EXP-0192).
        void* reflexSleepFn = nullptr;
        sl::Result const reflexResolve =
            g.getFeatureFunction(sl::kFeatureReflex, "slReflexSleep", reflexSleepFn);
        if (reflexResolve == sl::Result::eOk && reflexSleepFn) {
            g.reflexSleep = reinterpret_cast<PFun_slReflexSleep*>(reflexSleepFn);
        } else {
            ND_DEBUG(
                "[fg] streamline: Reflex slReflexSleep unavailable result={}",
                static_cast<int>(reflexResolve)
            );
        }
    }
    if (g.deviceSet && g.getFeatureFunction && g.reflexSleep) {
        void* fn = nullptr;
        // This is the runtime answering, so a failure here is a "no" the panel can
        // name, not a "not yet" (2026-12-08).
        sl::Result const resolved =
            g.getFeatureFunction(sl::kFeatureReflex, "slReflexSetOptions", fn);
        if (resolved == sl::Result::eOk && fn) {
            g.reflexSetOptions = reinterpret_cast<PFun_slReflexSetOptions*>(fn);
            gReflexSupport.store(Support::Yes, std::memory_order_release);
        } else {
            gReflexSupport.store(Support::No, std::memory_order_release);
        }
    }
    if (g.deviceSet && g.isSupported) {
        // Ask before loading: an adapter / driver / HAGS refusal is a reason the player
        // can act on, whereas "DLSS_G loaded=0" alone is not.
        LUID const     luid = static_cast<ID3D12Device*>(device)->GetAdapterLuid();
        sl::AdapterInfo adapter{};
        adapter.deviceLUID            = reinterpret_cast<uint8_t*>(const_cast<LUID*>(&luid));
        adapter.deviceLUIDSizeInBytes = sizeof(LUID);
        sl::Result const supported    = g.isSupported(sl::kFeatureDLSS_G, adapter);
        utils::logger().info("[fg] streamline: DLSS_G supported result={}", static_cast<int>(supported));
        if (supported != sl::Result::eOk && systemRefusal(supported)) {
            // A hard refusal: DLSS-G is never loaded on this system. The device itself is
            // set (Reflex/PCL still resolve above), but generation is not usable, so the
            // caller is told false; dlssgMode records "off" so dlssgOff() stays truthful.
            setUnavailable(Unavailable::Unsupported, static_cast<int>(supported));
            g.dlssgMode   = static_cast<int>(sl::DLSSGMode::eOff);
            g.dlssgFrames = 1;
            return false;
        }
    }
    if (g.deviceSet && g.setFeatureLoaded) {
        sl::Result const loadResult = g.setFeatureLoaded(sl::kFeatureDLSS_G, true);
        bool              loaded     = false;
        g.isLoaded(sl::kFeatureDLSS_G, loaded);
        // Release status line: "loaded" is exactly what turns the panel from 未接入
        // into a usable FG tab, so it must be readable without a TEST build.
        utils::logger().info(
            "[fg] streamline: DLSS_G loaded={} result={}",
            loaded ? 1 : 0,
            static_cast<int>(loadResult)
        );
        if (!loaded) {
            setUnavailable(
                systemRefusal(loadResult) ? Unavailable::Unsupported : Unavailable::NotLoaded,
                static_cast<int>(loadResult)
            );
        }
        if (loaded && !g.getFeatureFunction) setUnavailable(Unavailable::OptionsMissing);
        if (loaded && g.getFeatureFunction) {
            void* setOptionsFn = nullptr;
            void* getStateFn   = nullptr;
            sl::Result const setResolve =
                g.getFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", setOptionsFn);
            sl::Result const getResolve =
                g.getFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGGetState", getStateFn);
            if (setResolve == sl::Result::eOk && getResolve == sl::Result::eOk && setOptionsFn && getStateFn) {
                g.dlssgSetOptions = reinterpret_cast<PFun_slDLSSGSetOptions*>(setOptionsFn);
                g.dlssgGetState   = reinterpret_cast<PFun_slDLSSGGetState*>(getStateFn);
                sl::ViewportHandle viewport{0};
                sl::DLSSGOptions   options{};
                options.mode                 = sl::DLSSGMode::eOff;
                options.numFramesToGenerate  = 1;
                options.queueParallelismMode = sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
                sl::Result const optionsResult = g.dlssgSetOptions(viewport, options);
                if (optionsResult == sl::Result::eOk) {
                    g.dlssgMode   = static_cast<int>(options.mode);
                    g.dlssgFrames = static_cast<int>(options.numFramesToGenerate);
                }
                sl::DLSSGState   state{};
                sl::DLSSGOptions current{};
                sl::Result const stateResult = g.dlssgGetState(viewport, state, &current);
                if (stateResult == sl::Result::eOk) publishState(state, current);
                // Usable only once the initial "off" options were accepted; a refused
                // call leaves DLSS-G loaded but not controllable (review 2026-12-07 #1).
                if (optionsResult == sl::Result::eOk) {
                    setUnavailable(Unavailable::None);
                } else {
                    setUnavailable(Unavailable::OptionsMissing, static_cast<int>(optionsResult));
                }
                utils::diagLogger().info(
                    "[fg] streamline: DLSS_G options set={} state={} mode={} frames={} status=0x{:x} maxFrames={} presented={}",
                    static_cast<int>(optionsResult),
                    static_cast<int>(stateResult),
                    static_cast<int>(current.mode),
                    current.numFramesToGenerate,
                    static_cast<unsigned>(state.status),
                    state.numFramesToGenerateMax,
                    state.numFramesActuallyPresented
                );
            } else {
                setUnavailable(Unavailable::OptionsMissing, static_cast<int>(setResolve != sl::Result::eOk ? setResolve : getResolve));
                utils::logger().warn(
                    "[fg] streamline: DLSS_G options unavailable set={} get={} loaded={}",
                    static_cast<int>(setResolve),
                    static_cast<int>(getResolve),
                    loaded ? 1 : 0
                );
            }
        }
        if (loaded && g.featureVersion) {
            sl::FeatureVersion version{};
            if (g.featureVersion(sl::kFeatureDLSS_G, version) == sl::Result::eOk) {
                ND_DEBUG(
                    "[fg] streamline: version SL={}.{}.{} NGX={}.{}.{}",
                    version.versionSL.major,
                    version.versionSL.minor,
                    version.versionSL.build,
                    version.versionNGX.major,
                    version.versionNGX.minor,
                    version.versionNGX.build
                );
            }
        }
    }
    return g.deviceSet;
}

void noteDevice(void* device) {
    if (!device) {
        return;
    }
    // Keep one reference: the removed-reason query runs on the render path after the
    // game may already have released its own reference (device teardown), and reading
    // a freed COM object is exactly the kind of crash this file cannot afford.
    auto* incoming = static_cast<IUnknown*>(device);
    incoming->AddRef();
    auto* previous = static_cast<IUnknown*>(g.pendingDevice.exchange(device, std::memory_order_acq_rel));
    if (previous) {
        previous->Release();
    }
    if (!previous) {
        // Release-visible on purpose: with no recorded device the removed-reason check
        // is idle, and an idle check looks exactly like "no device loss happened"
        // (2026-12-09 22:30 session was judged on that silence). One line, first note.
        utils::diagLogger().info(
            "[fg] device: removed-reason watch armed 0x{:x}",
            reinterpret_cast<std::uintptr_t>(device)
        );
    }
    // EXP-0307: arm the D3D12 create probe on the first device, before any flip can
    // fail a creation. The probe keeps its own once-guard, so repeated calls are free.
    neurodragon::probe::crash::installDeviceProbe(device);
    if (g.ready) {
        ensureDevice(device);
    }
}

FrameState queryFrameState(unsigned frame) {
    FrameState out{};
    if (!g.dlssgGetState) return out;
    sl::ViewportHandle viewport{0};
    sl::DLSSGState state{};
    sl::DLSSGOptions current{};
    out.result = static_cast<int>(g.dlssgGetState(viewport, state, &current));
    if (out.result != 0) {
        // A failed query says nothing about the capability either: back to "not
        // answered yet" rather than claiming the runtime refuses VSync (2026-12-08).
        gVsyncSupport.store(Support::Unknown, std::memory_order_relaxed);
        // A failed query says nothing about this frame: do not let the last good
        // presented=4 keep the frame clock counting generated frames (review #8).
        gPresented.store(0, std::memory_order_relaxed);
        gStatusFlags.store(0, std::memory_order_relaxed);
    }
    if (out.result == 0) {
        publishState(state, current);
        out.status = static_cast<unsigned>(state.status);
        out.presented = state.numFramesActuallyPresented;
        gPresented.store(out.presented, std::memory_order_relaxed);
        gStatusFlags.store(out.status, std::memory_order_relaxed);
        out.fence = state.inputsProcessingCompletionFence;
        out.fenceValue = out.fence ? state.lastPresentInputsProcessingCompletionFenceValue : 0;
    }
    static uint64_t presented = 0;
    static unsigned queries = 0, errors = 0;
    static ULONGLONG started = GetTickCount64();
    static bool previousEnabled = false;
    static unsigned previousMultiplier = 0;
    bool const enabled = gDlssgAccepted.load(std::memory_order_relaxed);
    unsigned const multiplier = gActiveMultiplier.load(std::memory_order_relaxed);
    if (enabled != previousEnabled || multiplier != previousMultiplier) {
        presented = queries = errors = 0;
        started = GetTickCount64();
        previousEnabled = enabled;
        previousMultiplier = multiplier;
    } else {
        presented += out.presented;
        ++queries;
        errors += out.result != 0 ? 1u : 0u;
    }
    if (frame % 600 == 0 || (frame == 1 && out.result == 0)) {
        // One status line per ~10 s (the same cadence as [vv] heartbeat): release needs
        // the actual presented frame count to check a multiplier without a TEST build.
        if (out.result == 0) {
            utils::diagLogger().info(
                "[fg] streamline: DLSS_G state frame={} result=0 mode={} frames={} status=0x{:x} maxFrames={} presented={}",
                frame, static_cast<int>(current.mode), current.numFramesToGenerate,
                out.status, state.numFramesToGenerateMax, out.presented
            );
        } else {
            utils::logger().warn(
                "[fg] streamline: DLSS_G state query failed frame={} result={} status=0x{:x}",
                frame, out.result, out.status
            );
        }
    }
    ULONGLONG const now = GetTickCount64();
    if (now - started >= 2000) {
        ND_DEBUG("[fg] cadence: frame={} enabled={} multiplier={} queries={} presented={} errors={} elapsedMs={}",
                 frame, enabled ? 1 : 0, multiplier, queries, presented, errors, now - started);
        presented = queries = errors = 0;
        started = now;
    }
    return out;
}

void logDeviceRemovedReason(char const* when) {
    if (g.deviceLost.load(std::memory_order_acquire)) {
        return;
    }
    auto*          device = static_cast<ID3D12Device*>(g.pendingDevice.load(std::memory_order_acquire));
    HRESULT        reason = S_OK;
    if (device) {
        reason = device->GetDeviceRemovedReason();
    } else {
        // Say it out loud once: no recorded device means this check is idle, and an idle
        // check produces exactly the same silence as a healthy device. The 2026-12-09
        // 22:30 and 23:58 runs were read as "no loss happened" with no way to tell.
        static std::atomic<bool> warnedIdle{false};
        if (!warnedIdle.exchange(true, std::memory_order_relaxed)) {
            utils::logger().warn(
                "[fg] device: no device recorded yet at {}; the removed-reason check is idle",
                when ? when : "unknown"
            );
        }
    }
#ifdef TEST
    if (!FAILED(reason) && forcedDeviceLoss()) {
        utils::logger().info("[fg] device lost: TEST forced by NEURODRAGON_FG_DEVICE_LOST");
        reason = static_cast<HRESULT>(0x887A0006); // DXGI_ERROR_DEVICE_HUNG, synthetic
    }
#endif
    if (!FAILED(reason)) {
        return;
    }

    // Latch once. Any failed reason means the device cannot take new work (AccessDenied
    // included - it is what a shared resource reports on a lost adapter). After a
    // removal the game rebuilds its device and swap chain, and Streamline's DLSS-G
    // would try to rebuild its fake swap chain through a stale queue: that failure
    // cascade crashed the process on 2026-12-09 18:36 (d3d11 <- sl.common <-
    // sl.dlss_g). Keeping every later factory native removes the path entirely.
    if (g.deviceLost.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    utils::logger().warn(
        "[fg] device lost (0x{:08x}) after {}; FG stops for this session and every new swap chain stays native",
        static_cast<unsigned>(reason),
        when ? when : "unknown"
    );
    setUnavailable(Unavailable::DeviceLost, static_cast<int>(reason));
    gActiveMultiplier.store(0, std::memory_order_relaxed);
    gDlssgAccepted.store(false, std::memory_order_relaxed);
    gPresented.store(0, std::memory_order_relaxed);
}

bool deviceLost() { return g.deviceLost.load(std::memory_order_acquire); }

bool ensureDeviceFromQueue(void* queue) {
    if (!queue) {
        return false;
    }
    auto*         commandQueue = static_cast<ID3D12CommandQueue*>(queue);
    ID3D12Device* device       = nullptr;
    if (FAILED(commandQueue->GetDevice(IID_PPV_ARGS(&device))) || !device) {
        ND_DEBUG("[fg] streamline: queue GetDevice failed");
        return false;
    }
    bool const ok = ensureDevice(device);
    // The engine may create its device before our D3D12CreateDevice detour is in place
    // (2026-12-09 22:30 session: no "[fg] device created" line at all). The queue is the
    // same device, so take it here too - this is also what arms the removed-reason latch.
    noteDevice(device);
    device->Release();
    return ok;
}

bool unloadDlssg() {
    if (!g.setFeatureLoaded) {
        return false;
    }
    ND_DEBUG("[fg] streamline: DLSS_G unload begin");
    sl::Result const result = g.setFeatureLoaded(sl::kFeatureDLSS_G, false);
    ND_DEBUG("[fg] streamline: DLSS_G unload result={}", static_cast<int>(result));
    if (result == sl::Result::eOk) {
        if (g.shutdown) {
            ND_DEBUG("[fg] streamline: shutdown after DLSS_G unload begin");
            sl::Result const shutdownResult = g.shutdown();
            ND_DEBUG("[fg] streamline: shutdown after DLSS_G unload result={}", static_cast<int>(shutdownResult));
        }
        g.dlssgMode        = -1;
        g.dlssgFrames      = -1;
        g.dlssgRunAccepted = false;
        g.dlssgSetOptions  = nullptr;
        g.dlssgGetState    = nullptr;
        gDlssgAccepted.store(false, std::memory_order_relaxed);
        gActiveMultiplier.store(0, std::memory_order_relaxed);
        gReflexMode.store(0, std::memory_order_relaxed);
        gReflexSupport.store(Support::Unknown, std::memory_order_release);
        gVsyncSupport.store(Support::Unknown, std::memory_order_relaxed);
        gPresented.store(0, std::memory_order_relaxed);
        gStatusFlags.store(0, std::memory_order_relaxed);
        setUnavailable(Unavailable::Unloaded);
    }
    return result == sl::Result::eOk;
}

void shutdown() {
    if (g.shutdown) {
        g.shutdown();
    }
    if (g.module) {
        ::FreeLibrary(g.module);
        g.module = nullptr;
    }
    g.ready = false;
}

bool ready() { return g.ready; }

bool frameFunctions(FrameFunctions* out) {
    if (!out) {
        return false;
    }
    out->newFrameToken  = g.newFrameToken;
    out->setConstants   = g.setConstants;
    out->setTagForFrame = g.setTagForFrame;
    out->dlssgGetState  = g.dlssgGetState;
    out->pclSetMarker   = g.pclSetMarker;
    out->reflexSleep    = g.reflexSleep;
    return g.newFrameToken && g.setConstants && g.setTagForFrame;
}

bool dlssgOff() { return g.dlssgMode == static_cast<int>(sl::DLSSGMode::eOff); }

bool dlssgOn() { return gDlssgAccepted.load(std::memory_order_relaxed); }

Support fgVsyncSupport() { return gVsyncSupport.load(std::memory_order_relaxed); }

Support reflexSupport() { return gReflexSupport.load(std::memory_order_acquire); }

DlssgStatus dlssgStatus() {
    DlssgStatus out;
    out.unavailable      = static_cast<Unavailable>(gUnavailable.load(std::memory_order_acquire));
    out.code             = gUnavailableCode.load(std::memory_order_relaxed);
    out.available        = out.unavailable == Unavailable::None;
    out.maxMultiplier    = gMaxMultiplier.load(std::memory_order_relaxed);
    out.activeMultiplier = gActiveMultiplier.load(std::memory_order_relaxed);
    out.enabled          = gDlssgAccepted.load(std::memory_order_relaxed);
    out.reflex           = gReflexMode.load(std::memory_order_relaxed);
    out.presented        = gPresented.load(std::memory_order_relaxed);
    out.statusFlags      = gStatusFlags.load(std::memory_order_relaxed);
    out.transition       = static_cast<Transition>(gTransition.load(std::memory_order_relaxed));
    out.transitionCode   = gTransitionCode.load(std::memory_order_relaxed);
    return out;
}

char const* unavailableToken(Unavailable reason, int code) {
    switch (reason) {
    case Unavailable::None:           return "ok";
    case Unavailable::NotStarted:     return "not-started";
    case Unavailable::RuntimeMissing: return "runtime-missing";
    case Unavailable::Unsigned:       return "unsigned";
    case Unavailable::LoadFailed:     return "load-failed";
    case Unavailable::ExportMissing:  return "export-missing";
    case Unavailable::DeviceFailed:   return "device-failed";
    case Unavailable::DeviceLost:     return "device-lost";
    case Unavailable::NotLoaded:      return "not-loaded";
    case Unavailable::OptionsMissing: return "options-missing";
    case Unavailable::Unloaded:       return "unloaded";
    case Unavailable::InitFailed:
    case Unavailable::Unsupported:
        switch (static_cast<sl::Result>(code)) {
        case sl::Result::eErrorOSDisabledHWS:   return "hags-off";
        case sl::Result::eErrorDriverOutOfDate: return "driver-outdated";
        case sl::Result::eErrorOSOutOfDate:     return "os-outdated";
        case sl::Result::eErrorNoSupportedAdapterFound:
        case sl::Result::eErrorAdapterNotSupported:
        case sl::Result::eErrorFeatureNotSupported: return "gpu-unsupported";
        default: return reason == Unavailable::InitFailed ? "init-failed" : "gpu-unsupported";
        }
    }
    return "unknown";
}

char const* statusFlagToken(unsigned flags) {
    using S = sl::DLSSGStatus;
    if (flags & static_cast<unsigned>(S::eFailResolutionTooLow)) return "resolution-too-low";
    if (flags & static_cast<unsigned>(S::eFailReflexNotDetectedAtRuntime)) return "reflex-not-detected";
    if (flags & static_cast<unsigned>(S::eFailHDRFormatNotSupported)) return "hdr-format";
    if (flags & static_cast<unsigned>(S::eFailCommonConstantsInvalid)) return "constants-invalid";
    if (flags & static_cast<unsigned>(S::eFailGetCurrentBackBufferIndexNotCalled)) return "backbuffer-index";
    return flags ? "status-other" : nullptr;
}

// `mode` is an sl::ReflexMode value. Only an answered "yes" may call the export; an
// off request stays a no-op when the runtime has not answered yet.
static sl::Result setReflex(int mode) {
    mode = std::clamp(mode, 0, static_cast<int>(sl::ReflexMode::eLowLatency));
    if (reflexSupport() != Support::Yes) {
        return mode ? sl::Result::eErrorFeatureMissing : sl::Result::eOk;
    }
    sl::ReflexOptions options{};
    options.mode = static_cast<sl::ReflexMode>(mode);
    auto const result = g.reflexSetOptions(options);
    if (result == sl::Result::eOk) gReflexMode.store(mode, std::memory_order_relaxed);
    utils::diagLogger().info("[fg] Reflex requested={} result={} active={}", mode, static_cast<int>(result),
                         gReflexMode.load(std::memory_order_relaxed));
    return result;
}

bool setDlssgEnabled(bool enabled, unsigned multiplier, int reflexMode) {
    if (g.deviceLost.load(std::memory_order_acquire)) {
        // The panel may still hold an "on" request from before the loss; applying it
        // would hand the dead device to Streamline again. Recovery is a restart.
        return false;
    }
    unsigned const requested = multiplier < 2 ? 2 : (multiplier > 6 ? 6 : multiplier);
    unsigned const max       = gMaxMultiplier.load(std::memory_order_relaxed);
    unsigned const effective = max >= 2 && requested > max ? max : requested;
    uint32_t const frames    = effective - 1;

    sl::DLSSGMode const desired = enabled ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
    int const previousReflex = gReflexMode.load(std::memory_order_relaxed);
    // DLSS-G requires Reflex, so generating raises the floor to low latency; without
    // generation the mode is exactly what was chosen.
    int const wantedReflex =
        enabled ? std::max(reflexMode, static_cast<int>(sl::ReflexMode::eLowLatency))
                : std::clamp(reflexMode, 0, static_cast<int>(sl::ReflexMode::eLowLatency));
    if (!enabled && (g.dlssgMode == static_cast<int>(desired) || !g.dlssgSetOptions)) {
        return previousReflex == wantedReflex || setReflex(wantedReflex) == sl::Result::eOk;
    }
    if (g.dlssgMode == static_cast<int>(desired)
        && (desired == sl::DLSSGMode::eOff || g.dlssgFrames == static_cast<int>(frames))) {
        return desired == sl::DLSSGMode::eOff || g.dlssgRunAccepted;
    }
    if (!g.dlssgSetOptions) {
        return false;
    }

    int const previousMode       = g.dlssgMode;
    int const previousFrames     = g.dlssgFrames;
    bool const previousAccepted  = g.dlssgRunAccepted;

    sl::ViewportHandle viewport{0};
    sl::DLSSGOptions   options{};
    options.mode                 = desired;
    options.numFramesToGenerate  = frames;
    options.queueParallelismMode = sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
    sl::Result const optionsResult = g.dlssgSetOptions(viewport, options);
    if (optionsResult == sl::Result::eOk) {
        g.dlssgMode   = static_cast<int>(desired);
        g.dlssgFrames = static_cast<int>(frames);
        gActiveMultiplier.store(effective, std::memory_order_relaxed);
    }

    sl::Result const reflexResult = setReflex(wantedReflex);

    bool const requestSucceeded = optionsResult == sl::Result::eOk && reflexResult == sl::Result::eOk;
    bool const accepted         = enabled && requestSucceeded;
    sl::Result rollbackResult   = sl::Result::eOk;
    if (!requestSucceeded && previousMode >= 0) {
        sl::DLSSGOptions rollback{};
        rollback.mode                 = static_cast<sl::DLSSGMode>(previousMode);
        rollback.numFramesToGenerate  = previousFrames >= 0 ? static_cast<uint32_t>(previousFrames) : 1;
        rollback.queueParallelismMode = sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
        rollbackResult = g.dlssgSetOptions(viewport, rollback);
        if (rollbackResult == sl::Result::eOk) {
            g.dlssgMode   = previousMode;
            g.dlssgFrames = previousFrames;
            gActiveMultiplier.store(previousFrames >= 0 ? previousFrames + 1 : 0, std::memory_order_relaxed);
        }
        if (gReflexMode.load(std::memory_order_relaxed) != previousReflex) {
            setReflex(previousReflex);
        }
    }
    g.dlssgRunAccepted = accepted || (!requestSucceeded && previousAccepted && rollbackResult == sl::Result::eOk);
    gDlssgAccepted.store(g.dlssgRunAccepted, std::memory_order_relaxed);
    gTransitionCode.store(
        static_cast<int>(optionsResult != sl::Result::eOk ? optionsResult : reflexResult),
        std::memory_order_relaxed
    );
    gTransition.store(
        static_cast<unsigned>(!enabled ? Transition::None : accepted ? Transition::Accepted : Transition::Rejected),
        std::memory_order_relaxed
    );
    // The spec's C3 criterion: a release log must show the requested multiplier, the
    // accepted/restored state and the rollback, not only a TEST build.
    utils::logger().info(
        "[fg] streamline: DLSS_G transition mode={} options={} reflex={} frames={} requested={} max={} accepted={} rollback={} restored={}",
        static_cast<int>(desired),
        static_cast<int>(optionsResult),
        static_cast<int>(reflexResult),
        options.numFramesToGenerate,
        requested,
        max,
        accepted ? 1 : 0,
        static_cast<int>(rollbackResult),
        g.dlssgRunAccepted ? 1 : 0
    );
    return enabled ? accepted : requestSucceeded;
}

} // namespace neurodragon::fg::streamline
