#include "neurodragon/fg/SwapchainProbe.h"

#include "neurodragon/fg/FrameInputs.h"
#include "neurodragon/fg/Streamline.h"
#include "neurodragon/probe/CrashProbe.h"
#include "neurodragon/utils/Utils.h"

#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <string>

namespace neurodragon::fg::probe {

double msSinceProcessStart() {
    static ULONGLONG const start = [] {
        FILETIME creation{}, exit{}, kernel{}, user{};
        if (!::GetProcessTimes(::GetCurrentProcess(), &creation, &exit, &kernel, &user)) {
            return ULONGLONG{};
        }
        ULARGE_INTEGER value{};
        value.LowPart  = creation.dwLowDateTime;
        value.HighPart = creation.dwHighDateTime;
        return value.QuadPart;
    }();
    if (!start) return 0.0;

    FILETIME nowFileTime{};
    ::GetSystemTimeAsFileTime(&nowFileTime);
    ULARGE_INTEGER now{};
    now.LowPart  = nowFileTime.dwLowDateTime;
    now.HighPart = nowFileTime.dwHighDateTime;
    return now.QuadPart < start ? 0.0 : static_cast<double>(now.QuadPart - start) / 10000.0;
}

} // namespace neurodragon::fg::probe

// The functional part below (DXGI factory/device hooks, Streamline bootstrap, SL proxy
// chain Present) is a product path, not a diagnostic: it is compiled into release as
// well. The F0 observations around it (timestamps, caller stacks, request descriptions)
// only go through ND_DEBUG, which a release build compiles out.
#include <MinHook.h>
#include <dxgi1_4.h>

#include <atomic>
#include <mutex>
#include <string>

namespace neurodragon::fg::probe {
namespace {

using CreateFactoryFn    = HRESULT(WINAPI*)(REFIID, void**);
using CreateFactory2Fn   = HRESULT(WINAPI*)(UINT, REFIID, void**);
using CreateDeviceFn     = HRESULT(WINAPI*)(IUnknown*, int, REFIID, void**);
using CreateSwapChainFn  = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateForHwndFn    = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2*,
    IUnknown*,
    HWND,
    DXGI_SWAP_CHAIN_DESC1 const*,
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC const*,
    IDXGIOutput*,
    IDXGISwapChain1**
);
using CreateForWindowFn  = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2*,
    IUnknown*,
    IUnknown*,
    DXGI_SWAP_CHAIN_DESC1 const*,
    IDXGIOutput*,
    IDXGISwapChain1**
);
using CreateForComposeFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2*,
    IUnknown*,
    DXGI_SWAP_CHAIN_DESC1 const*,
    IDXGIOutput*,
    IDXGISwapChain1**
);
using ResizeBuffers1Fn   = HRESULT(STDMETHODCALLTYPE*)(
    IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, UINT const*, IUnknown* const*
);
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, DXGI_PRESENT_PARAMETERS const*);

// IDXGIFactory / IDXGIFactory2 vtable slots. Every Windows 10+ factory implements
// IDXGIFactory7, so all four slots exist on the object the game actually receives.
constexpr size_t kCreateSwapChainSlot      = 10;
constexpr size_t kCreateForHwndSlot        = 15;
constexpr size_t kCreateForCoreWindowSlot  = 16;
constexpr size_t kCreateForCompositionSlot = 24;
constexpr size_t kPresentSlot              = 8;
constexpr size_t kPresent1Slot             = 22;
constexpr size_t kResizeBuffers1Slot       = 39;

// One original per hooked entry point: MH_CreateHook stores the trampoline through
// the pointer it is given, so sharing one between two targets would leave the first
// detour calling the second target's trampoline.
CreateFactoryFn    gCreateFactory{};
CreateFactoryFn    gCreateFactory1{};
CreateFactory2Fn   gCreateFactory2{};
CreateDeviceFn     gCreateDevice{};
CreateSwapChainFn  gCreateSwapChain{};
CreateForHwndFn    gCreateForHwnd{};
CreateForWindowFn  gCreateForWindow{};
CreateForComposeFn gCreateForComposition{};
ResizeBuffers1Fn   gProxyResizeBuffers1{};
PresentFn          gProxyPresent{};
Present1Fn         gProxyPresent1{};

std::atomic_bool gInstalled{};
std::atomic_bool gFactoryHooked{};
std::atomic_bool gProxyChainHooked{};
std::mutex       gHookMutex;
void*            gHookedTargets[16]{};
int              gHookedCount{};
std::wstring     gModDir;

// SlInit must not run under the loader lock: load() deadlocked the client (0-byte log,
// no window). The first *game* factory call is outside it and still before the swap
// chain. Calls from this DLL (the overlay's temporary chain) are skipped.
bool internalCaller() {
    void*  frames[8]{};
    USHORT count = ::RtlCaptureStackBackTrace(1, 8, frames, nullptr);
    HMODULE self = nullptr;
    ::GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&gModDir),
        &self
    );
    for (USHORT i = 1; i < count; ++i) {
        HMODULE module = nullptr;
        if (::GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(frames[i]),
                &module
            )
            && module == self) {
            return true;
        }
    }
    return false;
}

bool ensureStreamline() {
    if (neurodragon::fg::streamline::ready()) {
        return true;
    }
    if (internalCaller()) {
        return false;
    }
    return neurodragon::fg::streamline::init(gModDir);
}

std::wstring moduleBaseName(void* address) {
    HMODULE module = nullptr;
    wchar_t path[MAX_PATH]{};
    if (!::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(address),
            &module
        )
        || !module || !::GetModuleFileNameW(module, path, MAX_PATH)) {
        return {};
    }
    std::wstring const full  = path;
    auto const         slash = full.find_last_of(L"\\/");
    return slash == std::wstring::npos ? full : full.substr(slash + 1);
}

bool selfModule(HMODULE module) {
    HMODULE self = nullptr;
    return ::GetModuleHandleExW(
               GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
               reinterpret_cast<LPCWSTR>(&gModDir),
               &self
           )
        && self == module;
}

// The game's own factory only: NvCamera and the overlay also create factories, and
// proxying those would attach Streamline to a swap chain we do not own.
bool gameCaller() {
    wchar_t exe[MAX_PATH]{};
    if (!::GetModuleFileNameW(nullptr, exe, MAX_PATH)) {
        return false;
    }
    std::wstring const full  = exe;
    auto const         slash = full.find_last_of(L"\\/");
    std::wstring const exeName = slash == std::wstring::npos ? full : full.substr(slash + 1);

    void*  frames[12]{};
    USHORT count = ::RtlCaptureStackBackTrace(1, 12, frames, nullptr);
    for (USHORT i = 0; i < count; ++i) {
        HMODULE module = nullptr;
        if (!::GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(frames[i]),
                &module
            )
            || !module || selfModule(module)) {
            continue;
        }
        return moduleBaseName(frames[i]) == exeName;
    }
    return false;
}

// A native swap-chain method reached through Streamline's proxy has an interposer
// frame on the stack; a direct call (the overlay's temporary chain) does not.
bool viaInterposer() {
    void*  frames[16]{};
    USHORT count = ::RtlCaptureStackBackTrace(1, 16, frames, nullptr);
    for (USHORT i = 0; i < count; ++i) {
        std::wstring const name = moduleBaseName(frames[i]);
        if (name == L"sl.interposer.dll" || name == L"sl.common.dll") {
            return true;
        }
    }
    return false;
}

void* maybeUpgradeFactory(void* native) {
    if (!native || internalCaller() || !gameCaller()) {
        return native;
    }
    if (neurodragon::fg::streamline::deviceLost()) {
        // After a device removal the game rebuilds its device and swap chain. Streamline's
        // DLSS-G has no valid queue to rebuild its fake swap chain with, and swapping the
        // factory is what puts the recovery chain through it (2026-12-09 18:36 crash:
        // d3d11 <- sl.common <- sl.dlss_g). The rest of this session stays native.
        static std::atomic<bool> loggedNativeFallback{false};
        if (!loggedNativeFallback.exchange(true, std::memory_order_relaxed)) {
            utils::logger().info("[fg] device lost: new factories stay native; FG is off for this session");
        }
        return native;
    }
    if (!ensureStreamline()) {
        return native;
    }
    void* proxy = native;
    if (neurodragon::fg::streamline::upgradeFactory(&proxy) && proxy) {
        ND_DEBUG(
            "[fg] factory upgraded to SL proxy 0x{:x} (native 0x{:x})",
            reinterpret_cast<std::uintptr_t>(proxy),
            reinterpret_cast<std::uintptr_t>(native)
        );
        return proxy;
    }
    // slInit succeeded but the factory could not be swapped: the game keeps its native
    // chain, so FG cannot dispatch. One release-visible line; never per frame.
    static std::atomic<bool> loggedUpgradeFailure{false};
    if (!loggedUpgradeFailure.exchange(true, std::memory_order_relaxed)) {
        utils::logger().warn("[fg] streamline: factory upgrade failed; FG stays on the native chain");
    }
    return native;
}

std::string callerStack() {
    void*       frames[16]{};
    USHORT      count = ::RtlCaptureStackBackTrace(1, 16, frames, nullptr);
    std::string text;
    for (USHORT i = 0; i < count && i < 6; ++i) {
        HMODULE module = nullptr;
        wchar_t path[MAX_PATH]{};
        if (!::GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(frames[i]),
                &module
            )
            || !module || !::GetModuleFileNameW(module, path, MAX_PATH)) {
            continue;
        }
        std::wstring const full  = path;
        auto const         slash = full.find_last_of(L"\\/");
        std::wstring const file  = slash == std::wstring::npos ? full : full.substr(slash + 1);
        std::string const  name(file.begin(), file.end());
        if (!text.empty()) text += " <- ";
        text += fmt::format(
            "{} +0x{:x}",
            name,
            reinterpret_cast<std::uintptr_t>(frames[i]) - reinterpret_cast<std::uintptr_t>(module)
        );
    }
    return text;
}

bool hookTarget(char const* name, void* target, void* detour, void** original) {
    if (!target || !detour || !original) return false;
    std::lock_guard lock(gHookMutex);
    for (int i = 0; i < gHookedCount; ++i) {
        if (gHookedTargets[i] == target) return true;
    }
    MH_STATUS status = ::MH_CreateHook(target, detour, original);
    if (status != MH_OK) {
        ND_DEBUG("[fg] hook {} failed create status={}", name, static_cast<int>(status));
        return false;
    }
    status = ::MH_EnableHook(target);
    if (status != MH_OK) {
        ::MH_RemoveHook(target);
        ND_DEBUG("[fg] hook {} failed enable status={}", name, static_cast<int>(status));
        return false;
    }
    if (gHookedCount < 16) gHookedTargets[gHookedCount++] = target;
    ND_DEBUG("[fg] hook {} at 0x{:x}", name, reinterpret_cast<std::uintptr_t>(target));
    return true;
}

void logFactory(char const* which, HRESULT hr, void* factory) {
    ND_DEBUG(
        "[fg] factory {} t={:.1f}ms tid={} hr=0x{:08x} factory=0x{:x} caller={}",
        which,
        msSinceProcessStart(),
        ::GetCurrentThreadId(),
        static_cast<unsigned>(hr),
        reinterpret_cast<std::uintptr_t>(factory),
        callerStack()
    );
}

void logRequest(
    char const* which,
    void*       factory,
    void*       device,
    HWND        hwnd,
    unsigned    width,
    unsigned    height,
    unsigned    format,
    unsigned    buffers,
    unsigned    usage,
    unsigned    flags,
    unsigned    effect,
    unsigned    scaling
) {
    ND_DEBUG(
        "[fg] {} req t={:.1f}ms tid={} factory=0x{:x} device=0x{:x} hwnd=0x{:x} {}x{} fmt={} buffers={} usage=0x{:x} flags=0x{:x} effect={} scaling={} caller={}",
        which,
        msSinceProcessStart(),
        ::GetCurrentThreadId(),
        reinterpret_cast<std::uintptr_t>(factory),
        reinterpret_cast<std::uintptr_t>(device),
        reinterpret_cast<std::uintptr_t>(hwnd),
        width,
        height,
        format,
        buffers,
        usage,
        flags,
        effect,
        scaling,
        callerStack()
    );
}

void logChain(char const* which, HRESULT hr, void* chain) {
    ND_DEBUG(
        "[fg] {} done t={:.1f}ms hr=0x{:08x} chain=0x{:x}",
        which,
        msSinceProcessStart(),
        static_cast<unsigned>(hr),
        reinterpret_cast<std::uintptr_t>(chain)
    );
}

// Detours are forward-declared because hookFactory() takes their addresses and is
// called from the factory detours above them.
HRESULT WINAPI createFactoryDetour(REFIID riid, void** out);
HRESULT WINAPI createFactory1Detour(REFIID riid, void** out);
HRESULT WINAPI createFactory2Detour(UINT flags, REFIID riid, void** out);
HRESULT STDMETHODCALLTYPE
createSwapChainDetour(IDXGIFactory* self, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out);
HRESULT STDMETHODCALLTYPE createForHwndDetour(
    IDXGIFactory2*                        self,
    IUnknown*                             device,
    HWND                                  hwnd,
    DXGI_SWAP_CHAIN_DESC1 const*          desc,
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC const* fullscreen,
    IDXGIOutput*                          restrictToOutput,
    IDXGISwapChain1**                     out
);
HRESULT STDMETHODCALLTYPE createForWindowDetour(
    IDXGIFactory2*               self,
    IUnknown*                    device,
    IUnknown*                    window,
    DXGI_SWAP_CHAIN_DESC1 const* desc,
    IDXGIOutput*                 restrictToOutput,
    IDXGISwapChain1**            out
);
HRESULT STDMETHODCALLTYPE createForCompositionDetour(
    IDXGIFactory2*               self,
    IUnknown*                    device,
    DXGI_SWAP_CHAIN_DESC1 const* desc,
    IDXGIOutput*                 restrictToOutput,
    IDXGISwapChain1**            out
);

// Install the swap-chain entry points on the first factory we see. The vtable slots
// are shared by every factory object of that class, so this is once per process.
void hookFactory(void* factory) {
    bool expected = false;
    if (!gFactoryHooked.compare_exchange_strong(expected, true)) return;

    void** vtbl = *reinterpret_cast<void***>(factory);
    if (!vtbl) {
        ND_DEBUG("[fg] factory 0x{:x} has no vtable", reinterpret_cast<std::uintptr_t>(factory));
        return;
    }

    hookTarget(
        "IDXGIFactory::CreateSwapChain",
        vtbl[kCreateSwapChainSlot],
        reinterpret_cast<void*>(&createSwapChainDetour),
        reinterpret_cast<void**>(&gCreateSwapChain)
    );

    IDXGIFactory2* factory2 = nullptr;
    if (SUCCEEDED(reinterpret_cast<IUnknown*>(factory)->QueryInterface(IID_PPV_ARGS(&factory2))) && factory2) {
        hookTarget(
            "IDXGIFactory2::CreateSwapChainForHwnd",
            vtbl[kCreateForHwndSlot],
            reinterpret_cast<void*>(&createForHwndDetour),
            reinterpret_cast<void**>(&gCreateForHwnd)
        );
        hookTarget(
            "IDXGIFactory2::CreateSwapChainForCoreWindow",
            vtbl[kCreateForCoreWindowSlot],
            reinterpret_cast<void*>(&createForWindowDetour),
            reinterpret_cast<void**>(&gCreateForWindow)
        );
        hookTarget(
            "IDXGIFactory2::CreateSwapChainForComposition",
            vtbl[kCreateForCompositionSlot],
            reinterpret_cast<void*>(&createForCompositionDetour),
            reinterpret_cast<void**>(&gCreateForComposition)
        );
        factory2->Release();
    } else {
        ND_DEBUG("[fg] factory 0x{:x} is not IDXGIFactory2", reinterpret_cast<std::uintptr_t>(factory));
    }
}

HRESULT WINAPI createFactoryDetour(REFIID riid, void** out) {
    HRESULT const hr = gCreateFactory ? gCreateFactory(riid, out) : E_FAIL;
    logFactory("CreateDXGIFactory", hr, out ? *out : nullptr);
    if (SUCCEEDED(hr) && out && *out) {
        void* const native = *out;
        hookFactory(native);
        *out = maybeUpgradeFactory(native);
    }
    return hr;
}

HRESULT WINAPI createFactory1Detour(REFIID riid, void** out) {
    HRESULT const hr = gCreateFactory1 ? gCreateFactory1(riid, out) : E_FAIL;
    logFactory("CreateDXGIFactory1", hr, out ? *out : nullptr);
    if (SUCCEEDED(hr) && out && *out) {
        void* const native = *out;
        hookFactory(native);
        *out = maybeUpgradeFactory(native);
    }
    return hr;
}

HRESULT WINAPI createFactory2Detour(UINT flags, REFIID riid, void** out) {
    HRESULT const hr = gCreateFactory2 ? gCreateFactory2(flags, riid, out) : E_FAIL;
    logFactory("CreateDXGIFactory2", hr, out ? *out : nullptr);
    if (SUCCEEDED(hr) && out && *out) {
        void* const native = *out;
        hookFactory(native);
        *out = maybeUpgradeFactory(native);
    }
    return hr;
}

HRESULT WINAPI createDeviceDetour(IUnknown* adapter, int level, REFIID riid, void** device) {
    HRESULT const hr = gCreateDevice ? gCreateDevice(adapter, level, riid, device) : E_FAIL;
    if (SUCCEEDED(hr) && device && *device) {
        void* const native = *device;
        ND_DEBUG(
            "[fg] device created 0x{:x} caller={}",
            reinterpret_cast<std::uintptr_t>(native),
            callerStack()
        );
        if (gameCaller() && neurodragon::fg::streamline::upgradeDevice(device)) {
            ND_DEBUG(
                "[fg] device upgraded to SL proxy 0x{:x} (native 0x{:x})",
                reinterpret_cast<std::uintptr_t>(*device),
                reinterpret_cast<std::uintptr_t>(native)
            );
        }
        // The overlay's throw-away device (ui/Overlay.cpp createTempD3D12) comes through
        // this detour too. D3D12 hands back the same object per adapter, so usually it
        // is the game's device again; but on a hybrid laptop where the default adapter
        // is not the game's, it would replace the device the removed-reason watch reads
        // and a real loss would never latch. Only a call made from this DLL with no game
        // frame above it is skipped.
        if (gameCaller() || !internalCaller()) {
            neurodragon::fg::streamline::noteDevice(native);
        } else {
            ND_DEBUG("[fg] device: own throw-away 0x{:x} not recorded", reinterpret_cast<std::uintptr_t>(native));
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE
createSwapChainDetour(IDXGIFactory* self, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out) {
    if (desc) {
        logRequest(
            "CreateSwapChain",
            self,
            device,
            desc->OutputWindow,
            desc->BufferDesc.Width,
            desc->BufferDesc.Height,
            static_cast<unsigned>(desc->BufferDesc.Format),
            desc->BufferCount,
            static_cast<unsigned>(desc->BufferUsage),
            desc->Flags,
            static_cast<unsigned>(desc->SwapEffect),
            0
        );
    }
    HRESULT const hr = gCreateSwapChain ? gCreateSwapChain(self, device, desc, out) : E_FAIL;
    logChain("CreateSwapChain", hr, out ? *out : nullptr);
    return hr;
}

HRESULT STDMETHODCALLTYPE createForHwndDetour(
    IDXGIFactory2*                        self,
    IUnknown*                             device,
    HWND                                  hwnd,
    DXGI_SWAP_CHAIN_DESC1 const*          desc,
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC const* fullscreen,
    IDXGIOutput*                          restrictToOutput,
    IDXGISwapChain1**                     out
) {
    if (!device) {
        // DXGI rejects this shape anyway, but Streamline is the caller right after a
        // device removal (it rebuilds its fake swap chain through the hooked factory
        // with no queue). Forwarding it to the proxy starts the failure cascade that
        // ended in sl.common (2026-12-09 18:36); refuse before touching Streamline.
        static std::atomic<bool> loggedNullDevice{false};
        if (!loggedNullDevice.exchange(true, std::memory_order_relaxed)) {
            utils::logger().warn("[fg] CreateSwapChainForHwnd without a device; refused without calling the proxy");
        }
        return DXGI_ERROR_INVALID_CALL;
    }
    if (desc) {
        // Take the device from the queue every time, not only through the interposer:
        // the engine can create its device before our D3D12CreateDevice detour exists,
        // and this call is the one that arms the device-lost latch.
        neurodragon::fg::streamline::ensureDeviceFromQueue(device);
        logRequest(
            "CreateSwapChainForHwnd",
            self,
            device,
            hwnd,
            desc->Width,
            desc->Height,
            static_cast<unsigned>(desc->Format),
            desc->BufferCount,
            static_cast<unsigned>(desc->BufferUsage),
            desc->Flags,
            static_cast<unsigned>(desc->SwapEffect),
            static_cast<unsigned>(desc->Scaling)
        );
    }
    HRESULT const hr =
        gCreateForHwnd ? gCreateForHwnd(self, device, hwnd, desc, fullscreen, restrictToOutput, out) : E_FAIL;
    logChain("CreateSwapChainForHwnd", hr, out ? *out : nullptr);
    return hr;
}

HRESULT STDMETHODCALLTYPE createForWindowDetour(
    IDXGIFactory2*               self,
    IUnknown*                    device,
    IUnknown*                    window,
    DXGI_SWAP_CHAIN_DESC1 const* desc,
    IDXGIOutput*                 restrictToOutput,
    IDXGISwapChain1**            out
) {
    if (desc) {
        logRequest(
            "CreateSwapChainForCoreWindow",
            self,
            device,
            nullptr,
            desc->Width,
            desc->Height,
            static_cast<unsigned>(desc->Format),
            desc->BufferCount,
            static_cast<unsigned>(desc->BufferUsage),
            desc->Flags,
            static_cast<unsigned>(desc->SwapEffect),
            static_cast<unsigned>(desc->Scaling)
        );
    }
    HRESULT const hr =
        gCreateForWindow ? gCreateForWindow(self, device, window, desc, restrictToOutput, out) : E_FAIL;
    logChain("CreateSwapChainForCoreWindow", hr, out ? *out : nullptr);
    return hr;
}

HRESULT STDMETHODCALLTYPE createForCompositionDetour(
    IDXGIFactory2*               self,
    IUnknown*                    device,
    DXGI_SWAP_CHAIN_DESC1 const* desc,
    IDXGIOutput*                 restrictToOutput,
    IDXGISwapChain1**            out
) {
    if (desc) {
        logRequest(
            "CreateSwapChainForComposition",
            self,
            device,
            nullptr,
            desc->Width,
            desc->Height,
            static_cast<unsigned>(desc->Format),
            desc->BufferCount,
            static_cast<unsigned>(desc->BufferUsage),
            desc->Flags,
            static_cast<unsigned>(desc->SwapEffect),
            static_cast<unsigned>(desc->Scaling)
        );
    }
    HRESULT const hr =
        gCreateForComposition ? gCreateForComposition(self, device, desc, restrictToOutput, out) : E_FAIL;
    logChain("CreateSwapChainForComposition", hr, out ? *out : nullptr);
    return hr;
}

void applyFgVsync(UINT& interval, UINT& flags) {
    if (flags & DXGI_PRESENT_TEST) return;
    bool const ready     = inputs::frameReady();
    bool const follow    = inputs::followGameVsync();
    bool const supported = streamline::fgVsyncSupport() == streamline::Support::Yes;
    UINT const requested = interval;
#ifdef TEST
    UINT const originalFlags = flags;
#endif
    if (ready) {
        if (!follow || !supported) interval = 0;
        if (interval) flags &= ~DXGI_PRESENT_ALLOW_TEARING;
        // No panel read-back and no per-frame debug line any more, so the transition is
        // what a release log records: once per change, it says what the proxy did with
        // the game's interval - including "follow" that the game answered with 0
        // (2026-12-08).
        static std::atomic<int> applied{-1};
        int const               now = interval ? 1 : 0;
        if (applied.exchange(now, std::memory_order_relaxed) != now) {
            utils::diagLogger().info(
                "[fg] vsync follow={} supported={} requested={} forwarded={}",
                follow,
                supported,
                requested,
                interval
            );
        }
    }
#ifdef TEST
    static thread_local unsigned samples{};
    if (samples++ % 300 == 0) {
        ND_DEBUG("[fg] vsync ready={} follow={} supported={} requested={} forwarded={} flags=0x{:x}->0x{:x}",
                 ready, follow, supported, requested, interval, originalFlags, flags);
    }
#endif
}

HRESULT STDMETHODCALLTYPE proxyPresentDetour(IDXGISwapChain* self, UINT interval, UINT flags) {
    // EXP-0188 fallback: the native Overlay Present draws the panel. No usable
    // backbuffer exists at this earlier proxy boundary, so do not draw or count twice.
    // Streamline's proxy Present itself performs DLSS-G when the frame is ready.
    if (neurodragon::fg::streamline::deviceLost()) {
        // DLSS-G must not see a lost device; present the native chain until the game
        // rebuilds its swap chain (which will stay native).
        auto* native = static_cast<IDXGISwapChain*>(neurodragon::fg::streamline::nativeInterface(self));
        if (native && native != self) {
            static std::atomic<bool> loggedNativePresent{false};
            if (!loggedNativePresent.exchange(true, std::memory_order_relaxed)) {
                utils::logger().warn("[fg] device lost: presenting the native chain; FG stays off");
            }
            return native->Present(interval, flags);
        }
    }
    applyFgVsync(interval, flags);
    return gProxyPresent ? gProxyPresent(self, interval, flags) : E_FAIL;
}

HRESULT STDMETHODCALLTYPE proxyPresent1Detour(
    IDXGISwapChain1* self,
    UINT interval,
    UINT flags,
    DXGI_PRESENT_PARAMETERS const* parameters
) {
    // EXP-0188 fallback: the native Overlay Present draws the panel. No usable
    // backbuffer exists at this earlier proxy boundary, so do not draw or count twice.
    if (neurodragon::fg::streamline::deviceLost()) {
        auto* native = static_cast<IDXGISwapChain*>(neurodragon::fg::streamline::nativeInterface(self));
        if (native && native != static_cast<IDXGISwapChain*>(self)) {
            static std::atomic<bool> loggedNativePresent1{false};
            if (!loggedNativePresent1.exchange(true, std::memory_order_relaxed)) {
                utils::logger().warn("[fg] device lost: presenting the native chain; FG stays off");
            }
            // Present1's dirty rects are dropped on this fallback: the chain is being
            // rebuilt anyway and a stale rect must not be forwarded to a lost device.
            return native->Present(interval, flags);
        }
    }
    applyFgVsync(interval, flags);
    return gProxyPresent1 ? gProxyPresent1(self, interval, flags, parameters) : E_FAIL;
}

HRESULT STDMETHODCALLTYPE proxyResizeBuffers1Detour(
    IDXGISwapChain3* self,
    UINT             bufferCount,
    UINT             width,
    UINT             height,
    DXGI_FORMAT      format,
    UINT             flags,
    UINT const*,
    IUnknown* const*
) {
    UINT const adjustedFlags = flags | DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    HRESULT const hr = self ? self->ResizeBuffers(bufferCount, width, height, format, adjustedFlags) : E_FAIL;
    ND_DEBUG(
        "[fg] proxy ResizeBuffers1 fallback buffers={} {}x{} flags=0x{:x}->0x{:x} hr=0x{:08x}",
        bufferCount,
        width,
        height,
        flags,
        adjustedFlags,
        static_cast<unsigned>(hr)
    );
    return hr;
}

} // namespace

void installSwapChainHook(void* swapChain) {
    if (!swapChain) return;
    if (neurodragon::fg::streamline::nativeInterface(swapChain) == swapChain) {
        // Native chain (runtime missing or factory upgrade failed): the overlay keeps
        // its own Present hook and FG never dispatches. One line explains the panel.
        static std::atomic<bool> loggedNative{false};
        if (!loggedNative.exchange(true, std::memory_order_relaxed)) {
            utils::logger().warn(
                "[fg] streamline: native swapchain 0x{:x}; FG stays on the native present",
                reinterpret_cast<std::uintptr_t>(swapChain)
            );
        }
        return;
    }
    if (gProxyChainHooked.exchange(true, std::memory_order_acq_rel)) return;

    auto*           base = static_cast<IUnknown*>(swapChain);
    IDXGISwapChain3* chain3{};
    if (FAILED(base->QueryInterface(IID_PPV_ARGS(&chain3))) || !chain3) {
        gProxyChainHooked.store(false, std::memory_order_release);
        return;
    }
    void** vtbl = *reinterpret_cast<void***>(chain3);
    bool ok = hookTarget(
        "SL proxy IDXGISwapChain::Present",
        vtbl[kPresentSlot],
        reinterpret_cast<void*>(&proxyPresentDetour),
        reinterpret_cast<void**>(&gProxyPresent)
    );
    ok &= hookTarget(
        "SL proxy IDXGISwapChain1::Present1",
        vtbl[kPresent1Slot],
        reinterpret_cast<void*>(&proxyPresent1Detour),
        reinterpret_cast<void**>(&gProxyPresent1)
    );
    ok &= hookTarget(
        "SL proxy IDXGISwapChain3::ResizeBuffers1",
        vtbl[kResizeBuffers1Slot],
        reinterpret_cast<void*>(&proxyResizeBuffers1Detour),
        reinterpret_cast<void**>(&gProxyResizeBuffers1)
    );
    chain3->Release();
    if (!ok) {
        gProxyChainHooked.store(false, std::memory_order_release);
        utils::logger().warn("[fg] streamline: SL proxy Present hooks failed; FG present gating is off");
        return;
    }
    utils::diagLogger().info("[fg] streamline: SL proxy chain hooked");
}

void install(std::wstring const& modDir) {
    gModDir = modDir;
    bool expected = false;
    if (!gInstalled.compare_exchange_strong(expected, true)) return;

    MH_STATUS status = ::MH_Initialize();
    if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
        utils::logger().warn("[fg] MinHook initialization failed ({})", static_cast<int>(status));
        gInstalled.store(false, std::memory_order_release);
        return;
    }

    HMODULE dxgi = ::GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = ::LoadLibraryW(L"dxgi.dll");
    if (!dxgi) {
        utils::logger().warn("[fg] dxgi.dll not loaded; FG cannot hook factory creation");
        gInstalled.store(false, std::memory_order_release);
        return;
    }

    auto const createFactory  = ::GetProcAddress(dxgi, "CreateDXGIFactory");
    auto const createFactory1 = ::GetProcAddress(dxgi, "CreateDXGIFactory1");
    auto const createFactory2 = ::GetProcAddress(dxgi, "CreateDXGIFactory2");

    bool any = false;
    if (createFactory) {
        any |= hookTarget(
            "CreateDXGIFactory",
            reinterpret_cast<void*>(createFactory),
            reinterpret_cast<void*>(&createFactoryDetour),
            reinterpret_cast<void**>(&gCreateFactory)
        );
    }
    if (createFactory1) {
        any |= hookTarget(
            "CreateDXGIFactory1",
            reinterpret_cast<void*>(createFactory1),
            reinterpret_cast<void*>(&createFactory1Detour),
            reinterpret_cast<void**>(&gCreateFactory1)
        );
    }
    if (createFactory2) {
        any |= hookTarget(
            "CreateDXGIFactory2",
            reinterpret_cast<void*>(createFactory2),
            reinterpret_cast<void*>(&createFactory2Detour),
            reinterpret_cast<void**>(&gCreateFactory2)
        );
    }
    if (HMODULE const d3d12 = ::GetModuleHandleW(L"d3d12.dll")) {
        if (auto const createDevice = ::GetProcAddress(d3d12, "D3D12CreateDevice")) {
            any |= hookTarget(
                "D3D12CreateDevice",
                reinterpret_cast<void*>(createDevice),
                reinterpret_cast<void*>(&createDeviceDetour),
                reinterpret_cast<void**>(&gCreateDevice)
            );
        }
    } else {
        ND_DEBUG("[fg] d3d12.dll not loaded; D3D12CreateDevice not hooked");
    }

    ND_DEBUG(
        "[fg] swapchain probe installed t={:.1f}ms hooks={} dxgi=0x{:x}",
        msSinceProcessStart(),
        any ? 1 : 0,
        reinterpret_cast<std::uintptr_t>(dxgi)
    );
    if (!any) {
        utils::logger().warn("[fg] no DXGI/D3D12 entry point could be hooked; FG is unavailable");
        gInstalled.store(false, std::memory_order_release);
        return;
    }
    utils::diagLogger().info("[fg] streamline: DXGI factory/device hooks installed (release bootstrap)");
    // EXP-0307: the engine's fatal reporter is the only consumer of the message
    // that names a failed renderer resource, and its sink terminates the process, so
    // the text never reaches a log. Arm the capture next to the DXGI hooks: mod load
    // is early enough for every report after the renderer exists.
    neurodragon::probe::crash::installEngineAssertHook();
}

void uninstall() {
    if (!gInstalled.exchange(false)) return;
    std::lock_guard lock(gHookMutex);
    for (int i = 0; i < gHookedCount; ++i) {
        ::MH_DisableHook(gHookedTargets[i]);
        ::MH_RemoveHook(gHookedTargets[i]);
    }
    gHookedCount = 0;
    gFactoryHooked.store(false, std::memory_order_release);
    gProxyChainHooked.store(false, std::memory_order_release);
}

} // namespace neurodragon::fg::probe
