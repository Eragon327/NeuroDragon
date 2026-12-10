#pragma once

#include <cstdint>
#include <string>

namespace neurodragon::fg::streamline {

/// F1 step 1: load Streamline from <mod>/fg-runtime, verify sl.interposer.dll's
/// signature, and call slInit in manual-hooking mode with DLSS-G / Reflex / PCL
/// requested. No factory or swap chain is touched - wrapping is step 2.
///
/// The runtime DLLs are the ones shipped next to the mod (sl.interposer/common/
/// dlss_g/reflex/pcl); nvngx_dlssg.dll is found in the driver store through
/// pathsToPlugins, so the driver owns it.
bool init(std::wstring const& modDir);

/// F1 step 2: replace a native IDXGIFactory with Streamline's proxy (manual hooking).
/// The caller keeps returning the proxy to the game; the native factory is still where
/// the swap-chain methods are hooked.
bool upgradeFactory(void** factory);

/// Replace the game's native D3D12 device with SL's proxy so CreateCommandQueue
/// reaches Streamline; slSetD3DDevice still receives the native device.
bool upgradeDevice(void** device);

/// Return the native swap-chain behind an SL proxy, or the input on failure. Used by
/// the F3 proxy Present path because the fake buffer is not ready for panel drawing yet.
void* nativeInterface(void* proxy);

/// Give Streamline the native device captured by D3D12CreateDevice.
bool ensureDevice(void* device);

/// The D3D12CreateDevice hook reports the game's device here (the swap-chain `device`
/// argument is the command queue, not the device - passing it to slSetD3DDevice
/// returned eErrorUnsupportedInterface).
void noteDevice(void* device);

struct FrameState {
    int result{-1};
    unsigned status{};
    unsigned presented{};
    void* fence{};
    uint64_t fenceValue{};
};

FrameState queryFrameState(unsigned frame);

/// F2: the per-frame exports a frame-input submission needs, resolved here and cast back
/// by fg/FrameInputs.cpp. Opaque on purpose - this header is included by files that must
/// not pull the Streamline SDK (the engine headers stub three d3d12 structs, so sl.h's
/// conversion operators do not compile there).
struct FrameFunctions {
    void* newFrameToken{};  ///< PFun_slGetNewFrameToken*
    void* setConstants{};   ///< PFun_slSetConstants*
    void* setTagForFrame{}; ///< PFun_slSetTagForFrame*
    void* dlssgGetState{};  ///< PFun_slDLSSGGetState*
    void* pclSetMarker{};   ///< PFun_slPCLSetMarker*
    void* reflexSleep{};    ///< PFun_slReflexSleep*
};

/// True once the three per-frame exports exist. They arrive in two steps - the core
/// three at slInit, the DLSS-G state query only after slSetD3DDevice - so a caller must
/// ask each frame instead of latching a false. `dlssgGetState` may stay null; the
/// input fence is then simply not tracked.
[[nodiscard]] bool frameFunctions(FrameFunctions* out);

/// True when the last accepted DLSS-G mode is `eOff`.
[[nodiscard]] bool dlssgOff();

/// True only when DLSS-G and Reflex were both accepted with generation on.
[[nodiscard]] bool dlssgOn();
/// Whether an optional Streamline capability may be used. `Unknown` is the state where
/// the runtime has not answered yet - no device, or no successful frame query - and the
/// panel has to say "not yet" instead of "no" (2026-12-08).
enum class Support { Unknown, Yes, No };

[[nodiscard]] Support fgVsyncSupport();
[[nodiscard]] Support reflexSupport();

/// Why DLSS-G cannot be used at all. One value per step that can stop it, so the panel
/// names the actual cause instead of always blaming a missing DLL (2026-12-07 audit A5b).
enum class Unavailable : unsigned {
    None = 0,       ///< DLSS-G options are resolved; usable
    NotStarted,     ///< no swap chain has reached Streamline yet
    RuntimeMissing, ///< <mod>\fg-runtime\sl.interposer.dll not found
    Unsigned,       ///< sl.interposer.dll present but its signature does not verify
    LoadFailed,     ///< LoadLibrary failed (code = GetLastError)
    ExportMissing,  ///< interposer lacks a core export (wrong Streamline version)
    InitFailed,     ///< slInit failed (code = sl::Result)
    Unsupported,    ///< OS / driver / adapter / HAGS refused (code = sl::Result)
    DeviceFailed,   ///< slSetD3DDevice failed (code = sl::Result)
    NotLoaded,      ///< DLSS_G feature did not load (code = sl::Result of the load)
    OptionsMissing, ///< DLSS_G loaded but its option functions did not resolve
    DeviceLost,     ///< the native device reported a failed removed reason (TDR/reset)
    Unloaded,       ///< unloaded on purpose (shutdown path)
};

/// Stable token for logs and the panel's text lookup (`ui.fg.why.<token>`). For
/// Unsupported / InitFailed the sl::Result picks the more specific token
/// (hags-off, driver-outdated, os-outdated, gpu-unsupported).
[[nodiscard]] char const* unavailableToken(Unavailable reason, int code);

/// Result of the last *enabling* request: whether Streamline took it.
enum class Transition : unsigned {
    None = 0, ///< no enabling request yet, or the last request was "off"
    Accepted,
    Rejected, ///< setOptions or Reflex refused; not retried until the request changes
};

struct DlssgStatus {
    unsigned    maxMultiplier{};    ///< device maximum (rendered + generated); 0 = not reported yet
    unsigned    activeMultiplier{}; ///< multiplier of the last accepted options
    bool        available{};        ///< == (unavailable == None)
    bool        enabled{};          ///< last accepted options are eOn (with Reflex)
    int         reflex{};           ///< Reflex mode actually set: 0 off / 1 low latency
    unsigned    presented{};        ///< numFramesActuallyPresented of the last state query (1 = pass-through)
    unsigned    statusFlags{};      ///< DLSSGStatus fail bits of the last state query
    Unavailable unavailable{Unavailable::NotStarted};
    int         code{};             ///< code of the failing step (see Unavailable)
    Transition  transition{};
    int         transitionCode{};   ///< sl::Result of the refused call when Rejected
};

/// Thread-safe snapshot for the panel. Multipliers count rendered + generated frames.
[[nodiscard]] DlssgStatus dlssgStatus();

/// Stable token for the first set DLSSGStatus fail bit, or nullptr when none is set.
[[nodiscard]] char const* statusFlagToken(unsigned flags);

/// Change DLSS-G and Reflex only when the requested mode or multiplier differs from
/// the last accepted options. This never repeats options frame-by-frame (EXP-0143).
bool setDlssgEnabled(bool enabled, unsigned multiplier = 2, int reflexMode = 0);

/// Notice a failed removed reason on the game's device. The first failure latches FG
/// off for the session (release-visible line): the game rebuilds its device and swap
/// chain after a removal, and Streamline's DLSS-G would otherwise try to rebuild its
/// fake swap chain on a stale queue and take the process down (2026-12-09 18:36).
void logDeviceRemovedReason(char const* when);

/// True once a device-loss latch was taken; every FG path stops touching Streamline.
[[nodiscard]] bool deviceLost();

/// Fallback for the swap-chain path: the queue's device via ID3D12CommandQueue::GetDevice.
bool ensureDeviceFromQueue(void* queue);

/// Unload DLSS-G, then shut down Streamline while its NGX instance manager is still
/// alive. The interposer stays loaded for the proxy swapchain's remaining lifetime.
bool unloadDlssg();

/// slShutdown + unload. Processes that are exiting do not need it (the project keeps
/// GPU-side objects for the process lifetime on purpose).
void shutdown();

[[nodiscard]] bool ready();

} // namespace neurodragon::fg::streamline
