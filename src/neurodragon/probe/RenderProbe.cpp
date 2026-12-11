#include "neurodragon/probe/RenderProbe.h"

#include "neurodragon/Config.h"
#include "neurodragon/Log.h"
#include "neurodragon/Test.h"
#include "neurodragon/utils/Utils.h"

#include "neurodragon/nr/D3D12Bridge.h"
#include "neurodragon/sr/SrSharpening.h"
#include "neurodragon/ui/Overlay.h"

// Engine frame builder (read-only): its upscaling factor is the one the scene
// render rect follows, independent of the DLSS optimal-settings answer.
#include "mc/common/Globals.h"
#include "mc/deps/minecraft_renderer/framebuilder/FrameBuilder.h"

#include "ll/api/event/EventBus.h"
#include "ll/api/event/client/ClientExitLevelEvent.h"
#include "ll/api/event/client/ClientJoinLevelEvent.h"
#include "ll/api/i18n/I18n.h"
#include "ll/api/memory/Hook.h"

#include <Windows.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>

#ifdef TEST
#include "neurodragon/NeuroDragon.h"
#include <array>
#include <filesystem>
#include <map>
#include <string>
#endif

// Read-only NGX/DLSS probe for the RT pipeline.
//
// Everything inside the game module is hooked with LeviLamina's macros: signature
// bytes are a valid IDENTIFIER, so there is no manual scanning and no
// ll::memory::hook. Only the two NGX exports need a manual address, because they
// live in _nvngx.dll which loads after this module.
//
// Log tags: [param] SetPtr  [param4] slot-4 unsigned Set  [eval] EvaluateFeature
//           [create] CreateFeature  [res] first sighting  [desc] sampled GetDesc
//           [dump] colour readback written
//
// Everything diagnostic - [param], [res], [desc], [eval], the colour dumps and
// the debug-level lines - exists only in a TEST build (src/neurodragon/Test.h).
// A release build keeps the functional hooks and the info/warn/error lines.

using namespace ll::i18n_literals;

namespace neurodragon::probe {
namespace {

using namespace std::chrono_literals;

std::atomic<std::uint64_t> gFrame{0};
std::atomic_bool           gWatcherStop{false};

// Manual hooks are not owned by a LeviLamina macro, so they must be recorded and
// removed on disable: a detour left behind points into an unloaded module and
// faults the next time the engine calls it (0xC0000005 at -1, 2026-10-21).
struct HookRecord {
    void* target = nullptr;
    void* detour = nullptr;
};
HookRecord       gHookRecords[6];
int              gHookCount = 0;
std::thread      gWatcherThread;
std::atomic_bool gNgxHooked{false};
std::atomic_bool gActive{true};
// Set by the client level events (below). Read per frame by NR's gate and by FG's
// requested mode: the mod treats "no level" as "the screen is the main menu".
std::atomic_bool gInWorld{false};

// ---------------------------------------------------------------------------
// Parameter object helpers. The vtable slot table is measured, not copied from
// the SDK header: Set 1 = pointer/resource, 3 = unsigned, 6 = float; Get 8/9
// return resources, 11 = unsigned. See docs/D-rt-dlss-nr-plan.md §4.
// ---------------------------------------------------------------------------

bool readable(void const* p, std::size_t bytes) {
    if (!p) {
        return false;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) {
        return false;
    }
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) {
        return false;
    }
    auto const start = reinterpret_cast<std::uintptr_t>(p);
    auto const begin = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
    return start + bytes <= begin + mbi.RegionSize;
}

struct NgxParamProbe {
    void* self = nullptr;

    template <class Fn>
    [[nodiscard]] Fn slot(int index) const {
        auto** vt = *reinterpret_cast<void***>(self);
        return reinterpret_cast<Fn>(vt[index]);
    }

    [[nodiscard]] unsigned u32(char const* name) const {
        unsigned value = 0;
        using Get      = int (*)(void*, char const*, unsigned int*);
        slot<Get>(11)(self, name, &value);
        return value;
    }

    [[nodiscard]] float f32(char const* name) const {
        float value = 0.0f;
        using Get   = int (*)(void*, char const*, float*);
        slot<Get>(14)(self, name, &value);
        return value;
    }

    [[nodiscard]] void* resAny(char const* name, int* slotOut = nullptr) const {
        static constexpr int kSlots[] = {8, 9, 14};
        using Get                     = int (*)(void*, char const*, void**);
        for (int const slotIndex : kSlots) {
            void* value = nullptr;
            (void)slot<Get>(slotIndex)(self, name, &value);
            if (value) {
                if (slotOut) {
                    *slotOut = slotIndex;
                }
                return value;
            }
        }
        return nullptr;
    }
};

bool validParamObj(void* p) {
    if (!p || !readable(p, sizeof(void*))) {
        return false;
    }
    auto** vt = *reinterpret_cast<void***>(p);
    return vt && readable(vt, 17 * sizeof(void*));
}

// What depth convention does this parameter object declare? DLSS-SR has no
// DepthInverted parameter - the runtime's string table does not contain the name -
// so the answer has to come from what it does read: a per-frame key if some
// producer writes one, then the create-time flag bit 3. Nothing readable means
// non-inverted, which is what the engine's own SR (flags 3) and our VV feature
// (flags 3) both declare for a d = 1 - near/z buffer with sky at 1.0.
// `source` is for the window log: 0 = parameter key, 1 = create flag, 2 = default.
int declaredDepthInverted(void* params, int* source = nullptr) {
    if (source) {
        *source = 2;
    }
    if (!validParamObj(params)) {
        return 0;
    }
    NgxParamProbe            probe{params};
    using GetU32 = int (*)(void*, char const*, unsigned*);
    unsigned value = 0;
    if (probe.slot<GetU32>(11)(params, "DepthInverted", &value) == 1) {
        if (source) {
            *source = 0;
        }
        return value != 0u ? 1 : 0;
    }
    if (probe.slot<GetU32>(11)(params, "DLSS.Feature.Create.Flags", &value) == 1) {
        if (source) {
            *source = 1;
        }
        return (value & 8u) != 0u ? 1 : 0; // NVSDK_NGX_DLSS_Feature_Flags_DepthInverted
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Resource reporting (TEST build only: [desc] / [res] diagnostics)
// ---------------------------------------------------------------------------

#ifdef TEST
void describeNow(char const* name, void* value) {
    if (!value) {
        return;
    }
    auto const info = nr::describe(value);
    utils::logger().info(
        "[desc] {} f={} p={:#x} fmt={} {}x{} mips={} flags={:#x}",
        name,
        gFrame.load(std::memory_order_relaxed),
        reinterpret_cast<std::uintptr_t>(value),
        info.format,
        info.width,
        info.height,
        info.mips,
        info.flags
    );
}

// First sighting of each texture gets a full GetDesc; afterwards only
// null <-> set transitions are reported.
struct ResourceWatch {
    char const* name      = nullptr;
    void*       last      = nullptr;
    bool        described = false;
};

std::array<ResourceWatch, 4> gResourceWatch{
    {
     {"Color"},
     {"Depth"},
     {"MotionVectors"},
     {"Output"},
     }
};

void watchResource(char const* name, void* value) {
    auto&      log   = utils::logger();
    auto const frame = gFrame.load(std::memory_order_relaxed);
    for (auto& w : gResourceWatch) {
        if (!w.name || std::strcmp(w.name, name) != 0) {
            continue;
        }
        if (!w.described && value) {
            w.described     = true;
            auto const info = nr::describe(value);
            log.debug(
                "[res] {} f={} p={:#x} dev={:#x} fmt={} {}x{} arr={} mips={} flags={:#x}",
                name,
                frame,
                reinterpret_cast<std::uintptr_t>(value),
                reinterpret_cast<std::uintptr_t>(info.device),
                info.format,
                info.width,
                info.height,
                info.depthOrArray,
                info.mips,
                info.flags
            );
        }
        bool const wasNull = w.last == nullptr;
        bool const isNull  = value == nullptr;
        if (wasNull != isNull) {
            log.debug("[res] {} f={} -> {}", name, frame, isNull ? "null" : "set");
        }
        w.last = value;
        return;
    }
}
#endif

// ---------------------------------------------------------------------------
// Capture the engine's NGX identity.
//
// The engine answers CreateFeature/EvaluateFeature through _nvngx.dll, but its
// Init may go through the app-facing shim "nvngx.dll" (a different module with
// its own exports), which is why hooking only _nvngx.dll never saw an Init. Hook
// both modules as soon as either appears - that is the whole point here.
// ---------------------------------------------------------------------------
using NgxInitFn        = int (*)(unsigned long long, wchar_t const*, void*, int);
using NgxInitExtFn     = int (*)(unsigned long long, wchar_t const*, void*, int, void const*);
using NgxInitProjectFn = int (*)(char const*, int, char const*, wchar_t const*, void*, int, void const*);

NgxInitFn        gInitOriginal        = nullptr;
NgxInitExtFn     gInitExtOriginal     = nullptr;
NgxInitProjectFn gInitProjectOriginal = nullptr;
std::atomic_bool gInitHooked{false};

int ngxInitDetour(unsigned long long appId, wchar_t const* dataPath, void* device, int apiVersion) {
#ifdef TEST
    utils::logger().info("[init] Init appId={:#x} api={:#x}", appId, static_cast<unsigned>(apiVersion));
#endif
    nr::nrSetEngineInit(appId, dataPath);
    return gInitOriginal ? gInitOriginal(appId, dataPath, device, apiVersion) : static_cast<int>(0xBAD00007u);
}

int ngxInitExtDetour(
    unsigned long long appId,
    wchar_t const*     dataPath,
    void*              device,
    int                apiVersion,
    void const*        params
) {
#ifdef TEST
    utils::logger().info("[init] Init_Ext appId={:#x} api={:#x}", appId, static_cast<unsigned>(apiVersion));
#endif
    nr::nrSetEngineInit(appId, dataPath);
    return gInitExtOriginal ? gInitExtOriginal(appId, dataPath, device, apiVersion, params)
                            : static_cast<int>(0xBAD00007u);
}

int ngxInitProjectDetour(
    char const*    projectId,
    int            engineType,
    char const*    engineVersion,
    wchar_t const* dataPath,
    void*          device,
    int            apiVersion,
    void const*    info
) {
#ifdef TEST
    utils::logger().info(
        "[init] Init_ProjectID project={} engineType={} engineVersion={} api={:#x}",
        projectId ? projectId : "?",
        engineType,
        engineVersion ? engineVersion : "?",
        static_cast<unsigned>(apiVersion)
    );
#endif
    nr::nrSetEngineInit(0x0876232Cu, dataPath);
    return gInitProjectOriginal
             ? gInitProjectOriginal(projectId, engineType, engineVersion, dataPath, device, apiVersion, info)
             : 0xBAD00007;
}

void hookInitOn(HMODULE module, [[maybe_unused]] char const* which) {
    if (!module) {
        return;
    }
    struct Entry {
        char const* name;
        void*       detour;
        void**      original;
    };
    Entry const entries[] = {
        {"NVSDK_NGX_D3D12_Init",                reinterpret_cast<void*>(&ngxInitDetour), reinterpret_cast<void**>(&gInitOriginal)},
        {"NVSDK_NGX_D3D12_Init_Ext",
         reinterpret_cast<void*>(&ngxInitExtDetour),
         reinterpret_cast<void**>(&gInitExtOriginal)                                                                             },
        {"NVSDK_NGX_D3D12_Init_ProjectID",
         reinterpret_cast<void*>(&ngxInitProjectDetour),
         reinterpret_cast<void**>(&gInitProjectOriginal)                                                                         },
        {"NVSDK_NGX_D3D12_Init_with_ProjectID",
         reinterpret_cast<void*>(&ngxInitProjectDetour),
         reinterpret_cast<void**>(&gInitProjectOriginal)                                                                         },
    };
    for (auto const& e : entries) {
        auto* target = reinterpret_cast<void*>(GetProcAddress(module, e.name));
        if (!target) {
            continue;
        }
        // No thread suspension: this runs from a watcher thread and the window in
        // which _nvngx.dll becomes visible is exactly the window in which the game
        // is still inside the loader lock. Suspending the loader thread there
        // deadlocked the client at startup (hangs right after the first
        // [rt] dispatch, where the good runs logged "[init] hooked ...").
        // LeviLamina's own AUTO hooks install with suspendThreads = false too.
        if (ll::memory::hook(
                target,
                e.detour,
                e.original,
                ll::memory::HookPriority::Normal,
                false /* suspendThreads */
            )
            == 0) {
            ND_DEBUG("[init] hooked {} on {}", e.name, which);
        }
    }
    gInitHooked.store(true, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Stage 2: NR feature (NGX 0x12) at the engine's render resolution.
//
// Off unless config.json (nr.enabled) says so. When on, one
// feature is created on the first frame whose colour/depth/MV are all bound,
// evaluated for a 60-frame window, timed with GPU timestamps and dumped twice
// (our output + the engine's Color) so "it ran" can be checked by eye.
// The engine's DLSS keeps its own inputs unless config.json asks for
// Replace=1, which copies the NR result back into Color (docs/D §6.14 route A,
// NR never upscales - the engine's DLSS still does the upscaling).
// ---------------------------------------------------------------------------

bool                   gNrEnabled    = false;
bool                   gNrStartTried = false;
std::atomic<unsigned>  gNrDiagState{0};
bool                   gNrWindowOpen = false;
int           gNrWindowIndex = -1;
std::uint64_t gWindowAnchor  = 0;
std::uint64_t gNrWindowStart = 0;
std::uint64_t gNrWindowEnd   = 0;
std::uint64_t gNrDumpFrame   = 0;
std::uint64_t gNrReportAt    = 0;

// Short windows spaced far apart: the first ones run in the menu (no ray
// tracing, Color is black), later ones land inside a world and after the world
// finished loading. The dumps carry the window index, so the in-world pair is
// easy to pick out.
constexpr int           kNrWindows       = 10;
constexpr std::uint64_t kNrWindowLength  = 60;
constexpr std::uint64_t kNrWindowSpacing = 900;
constexpr std::uint64_t kNrReportTail    = 4; // let the last timestamp pair retire
// EXP-0147: the window dumps copy NR/the engine's Output and transition them with
// an assumed ALL_SHADER_RESOURCE state. The shrink flashes line up with the window
// schedule, so keep the dump path out of the render run until that is disproved.
constexpr bool          kNrDumps         = false;
// A sentinel that does not wrap: `gNrDumpFrame + 36` has to stay far away from any
// real frame number. ~0ull + 2 wrapped to 1 and made the window-#0 dumps fire at
// frames 1..35 (EXP-0147).
constexpr std::uint64_t kNoDumpFrame    = ~std::uint64_t{0} - 4096;

#ifdef TEST
void nrDumpName(char* buffer, std::size_t size, char const* stem, int index) {
    std::snprintf(buffer, size, "%s_w%d.bmp", stem, index);
}

std::atomic_bool          gNrToneDumpRequested{false};
std::uint64_t             gNrToneDumpFrame = 0;
unsigned long long        gNrToneDumpTick  = 0;

void nrToneDumpName(char* buffer, std::size_t size, unsigned long long tick, char const* stage) {
    std::snprintf(buffer, size, "tone_%llu_%s.bmp", tick, stage);
}
#endif

// Color is pure black until a world is loaded (and ray tracing is on), so the
// whole NR measurement is gated on the client level actually being there.
// Building the feature in the menu would also bake the menu's frame in before
// the first real frame, and any window spent there would only dump black.
// A level change resets temporal history and restarts the dump/timing window
// schedule. Since 2026-12-11 the level also drives the world gate the player asked
// for: NR and FG stop at ClientExitLevelEvent and start again at ClientJoinLevelEvent
// (Config.h nrActive/fgActive), with one `[world]` line per transition as evidence.
std::atomic_bool       gRestartWindows{false};
ll::event::ListenerPtr gJoinLevelListener;
ll::event::ListenerPtr gExitLevelListener;

void registerLevelListeners() {
    auto& bus          = ll::event::EventBus::getInstance();
    gJoinLevelListener = bus.emplaceListener<ll::event::client::ClientJoinLevelEvent>([](auto&) {
        gInWorld.store(true, std::memory_order_relaxed);
        utils::logger().info("[world] level: joined; NR/FG world gate open");
        nr::nrNotifyLevelLoaded();
        gRestartWindows.store(true, std::memory_order_relaxed);
    });
    gExitLevelListener = bus.emplaceListener<ll::event::client::ClientExitLevelEvent>([](auto&) {
        gInWorld.store(false, std::memory_order_relaxed);
        utils::logger().info("[world] level: exited; NR/FG world gate closed");
        gRestartWindows.store(true, std::memory_order_relaxed);
    });
    ND_DEBUG("[nr] level 监听 join={} exit={}", gJoinLevelListener != nullptr, gExitLevelListener != nullptr);
}


// ---------------------------------------------------------------------------
// Game-module hooks (signature identifiers, auto-registered at load)
// ---------------------------------------------------------------------------

#ifdef TEST
// ---------------------------------------------------------------------------
// Diagnostic hooks (TEST build only, src/neurodragon/Test.h): the engine's NGX
// parameter setters and the game-side CreateFeature wrapper. Nothing in a release
// build observes these calls.
//
// Signature identifiers are parsed once and handed to the hook macros as
// SignatureView, which is the form resolveIdentifier() accepts.
// ---------------------------------------------------------------------------
namespace sig {
inline ll::memory::Signature const kSigSetPtr = ll::memory::Signature::parse(
    "48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18 41 56 48 83 EC 20 48 8B 01 4C 8B F1 49 8B F8 48 8B F2 48 8B 58 08 48 "
    "8B CB"
);
inline ll::memory::Signature const kSigSetF = ll::memory::Signature::parse(
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 30 48 8B 01 48 8B F1 0F 29 74 24 20 48 8B FA 0F 28 F2"
);
inline ll::memory::Signature const kSigSetUI = ll::memory::Signature::parse(
    "48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18 41 56 48 83 EC 20 48 8B 01 4C 8B F1 41 8B F8 48 8B F2 48 8B 58 18 48 "
    "8B CB"
);
inline ll::memory::Signature const kSigSet4 = ll::memory::Signature::parse(
    "48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18 41 56 48 83 EC 20 48 8B 01 4C 8B F1 41 8B F8 48 8B F2 48 8B 58 20"
);
inline ll::memory::Signature const kSigCreateWrapper = ll::memory::Signature::parse(
    "48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 20 48 83 3D ?? ?? ?? ?? 00"
);
} // namespace sig

// ---------------------------------------------------------------------------
// NGX parameter contract log.
//
// Every Set* the engine performs is recorded by name; value changes are logged
// (budgeted) when config.json sets nr.paramLog. This is how we learn the
// exact parameter set - sizes, subrects, jitter, MV scale, exposure, presets -
// that the engine's own DLSS SR is driven with.
// ---------------------------------------------------------------------------
std::map<std::string, std::string> gParamSeen;
std::atomic<int>                   gParamBudget{800};
std::atomic<bool>                  gParamDumped{false};

void recordParam(char const* name, char const* text) {
    if (!name || !text) {
        return;
    }
    auto it = gParamSeen.find(name);
    if (it != gParamSeen.end() && it->second == text) {
        return;
    }
    gParamSeen[name] = text;
    if (!nr::nrParamLogEnabled()) {
        return;
    }
    // First time logging is on, dump everything recorded so far: the important
    // setup parameters (sizes, subrects, presets) are written once at creation and
    // would otherwise never show up as a "change".
    if (!gParamDumped.exchange(true)) {
        auto& logger = utils::logger();
        for (auto const& [key, value] : gParamSeen) {
            logger.info("[ngxset] {} = {} (initial)", key, value);
        }
    }
    if (gParamBudget.fetch_sub(1, std::memory_order_relaxed) <= 0) {
        return;
    }
    utils::logger().info("[ngxset] {} = {} f={}", name, text, gFrame.load(std::memory_order_relaxed));
}

// SetPtr(param, name, value): the resource overload.
LL_AUTO_STATIC_HOOK(
    ParamSetPtrHook,
    HookPriority::Normal,
    ::ll::memory::SignatureView{sig::kSigSetPtr},
    void,
    void*       param,
    char const* name,
    void*       value
) {
    origin(param, name, value);
    if (!name) {
        return;
    }
    char text[32];
    std::snprintf(
        text,
        sizeof(text),
        "%#llx",
        static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(value))
    );
    recordParam(name, text);
    // The engine rewrites Color/Output every frame (Output alternates between two
    // textures), so log the first frames only and then sparsely.
    static std::atomic<std::uint64_t> calls{0};
    auto const                        n     = calls.fetch_add(1, std::memory_order_relaxed) + 1;
    auto const                        frame = gFrame.load(std::memory_order_relaxed);
    if (frame >= 32 && n % 600 != 0) {
        return;
    }
    utils::logger().info(
        "[param] SetPtr {} f={} tid={} = {:#x}",
        name,
        frame,
        GetCurrentThreadId(),
        reinterpret_cast<std::uintptr_t>(value)
    );
}

// Set(param, name, float).
LL_AUTO_STATIC_HOOK(
    ParamSetFHook,
    HookPriority::Normal,
    ::ll::memory::SignatureView{sig::kSigSetF},
    void,
    void*       param,
    char const* name,
    float       value
) {
    origin(param, name, value);
    char text[32];
    std::snprintf(text, sizeof(text), "%.6g", static_cast<double>(value));
    recordParam(name, text);
}

// Set(param, name, unsigned) - slot 3.
LL_AUTO_STATIC_HOOK(
    ParamSetUIHook,
    HookPriority::Normal,
    ::ll::memory::SignatureView{sig::kSigSetUI},
    void,
    void*       param,
    char const* name,
    unsigned    value
) {
    origin(param, name, value);
    char text[32];
    std::snprintf(text, sizeof(text), "%u", value);
    recordParam(name, text);
}

// Set(param, name, unsigned) - slot 4. The DLSS creation path feeds it the sizes
// (Width/Height, OutWidth/OutHeight, subrect dimensions), so this is the hook that
// reports what resolution the engine believes it renders at.
LL_AUTO_STATIC_HOOK(
    ParamSet4Hook,
    HookPriority::Normal,
    ::ll::memory::SignatureView{sig::kSigSet4},
    void,
    void*       param,
    char const* name,
    unsigned    value
) {
    origin(param, name, value);
    char text[32];
    std::snprintf(text, sizeof(text), "%u", value);
    recordParam(name, text);
    static std::atomic<std::uint64_t> calls{0};
    auto const                        n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 200) {
        utils::logger().info("[param4] {} f={} = {}", name ? name : "?", gFrame.load(std::memory_order_relaxed), value);
    }
}

// Game-side CreateFeature wrapper: catches the very first call regardless of when
// _nvngx.dll finishes loading.
LL_AUTO_STATIC_HOOK(
    CreateWrapperHook,
    HookPriority::Normal,
    ::ll::memory::SignatureView{sig::kSigCreateWrapper},
    int,
    void*  cmdList,
    int    feature,
    void*  params,
    void** handle
) {
    int const result = origin(cmdList, feature, params, handle);
    auto&     log    = utils::logger();
    log.debug(
        "[create] feature={} params={:#x} ret={:#x} handle={:#x}",
        feature,
        reinterpret_cast<std::uintptr_t>(params),
        static_cast<unsigned>(result),
        handle ? reinterpret_cast<std::uintptr_t>(*handle) : std::uintptr_t{0}
    );
    return result;
}
#endif

// ---------------------------------------------------------------------------
// NGX exports (_nvngx.dll). Manual address + registration: the module loads after
// this one, and the macros resolve identifiers inside the game module only.
// ---------------------------------------------------------------------------

using NgxEvalFn   = int (*)(void* cmdList, void* handle, void const* params, void* callback, void* userData);
using NgxCreateFn = int (*)(void* cmdList, int feature, void* params, void** handle);

// Read-only view of the engine frame builder: getRenderResolution() is the size
// the scene actually renders at, getUpscalingFactor() is the factor the scene
// render rect follows. Neither comes from the DLSS sizing callback, which is why
// changing the DLSS quality never filled the black area (2026-10-23).
namespace {
std::atomic<std::uintptr_t> gFbFactorTable{0};
std::atomic<std::size_t>    gFbIndexOffset{0};
std::atomic<void*>          gFbObject{nullptr};
std::atomic<bool>           gFbProbed{false};
std::atomic<unsigned>       gFbPatchedIndex{0xFFFFFFFFu};
std::atomic<unsigned>       gFbPatchedOrigBits{0};
} // namespace

// getUpscalingFactor() is vtable slot 83 (our own call compiles to
// `call [rax+0x298]`). It returns table[index] when ray tracing is on and
// index <= 4, otherwise 1.0; the table is [0.5, 0.58, 0.667, 0.3334, 0.75].
// That value is what the scene render rect follows, which is why changing the
// DLSS quality or the renderer's factor field never filled the frame. Locate the
// table from the getter's `lea rcx,[rip+disp]` and patch the entry once.
std::size_t probeFrameBuilderFactor(void* fb) {
    if (gFbProbed.exchange(true, std::memory_order_relaxed)) {
        return gFbIndexOffset.load(std::memory_order_relaxed);
    }
    auto* vt     = *reinterpret_cast<std::uintptr_t**>(fb);
    auto* module = reinterpret_cast<std::uint8_t*>(::GetModuleHandleW(nullptr));
    if (!vt || !module) {
        utils::logger().warn("[sr] fb factor table: no vtable (internal-resolution control unavailable)");
        return 0;
    }
    auto*      dos   = reinterpret_cast<IMAGE_DOS_HEADER*>(module);
    auto*      nt    = reinterpret_cast<IMAGE_NT_HEADERS64*>(module + dos->e_lfanew);
    auto const begin = reinterpret_cast<std::uintptr_t>(module);
    auto const end   = begin + nt->OptionalHeader.SizeOfImage;
    auto*      fn    = reinterpret_cast<std::uint8_t*>(vt[83]);
    auto const addr  = reinterpret_cast<std::uintptr_t>(fn);
    if (addr < begin || addr >= end) {
        utils::logger().warn("[sr] fb factor table: slot 83 outside image (internal-resolution control unavailable)");
        return 0;
    }
    // 48 8D 0D disp32 = lea rcx,[rip+disp]; the displacement points at the table.
    for (int k = 0; k + 7 <= 96; ++k) {
        if (fn[k] != 0x48 || fn[k + 1] != 0x8D || fn[k + 2] != 0x0D) {
            continue;
        }
        auto const disp  = *reinterpret_cast<std::int32_t*>(fn + k + 3);
        auto*      table = fn + k + 7 + disp;
        auto const taddr = reinterpret_cast<std::uintptr_t>(table);
        if (taddr < begin || taddr >= end) {
            continue;
        }
        float const first = *reinterpret_cast<float*>(table);
        if (first < 0.2f || first > 1.5f) {
            continue;
        }
        unsigned const index = *reinterpret_cast<unsigned const*>(static_cast<std::uint8_t*>(fb) + 0x57c);
        if (index > 4) {
            continue;
        }
        gFbFactorTable.store(taddr, std::memory_order_relaxed);
        gFbIndexOffset.store(0x57c, std::memory_order_relaxed);
        gFbObject.store(fb, std::memory_order_relaxed);
        nr::srSetFactorTable(true);
        utils::diagLogger().info(
            "[sr] fb factor table_rva={:#x} index={} current={:.3f}",
            taddr - begin,
            index,
            static_cast<double>(*reinterpret_cast<float*>(table + index * 4))
        );
        return 0x57c;
    }
    utils::logger().warn("[sr] fb factor table: lea not found (internal-resolution control unavailable)");
    return 0;
}

// Per-frame patch of the table entry the getter reads. This is the single knob
// behind "internal resolution": the DLSS quality slot is set separately, the
// scene factor here, and both use the same percentage. With the config at 0 the
// original table entry is restored, so "follow the engine" leaves no trace.
namespace {
unsigned floatToBits(float value) {
    unsigned bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

float bitsToFloat(unsigned bits) {
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}
} // namespace

void driveFrameBuilderFactor() {
    auto* tableBytes = reinterpret_cast<std::uint8_t*>(gFbFactorTable.load(std::memory_order_relaxed));
    auto* fb         = static_cast<std::uint8_t*>(gFbObject.load(std::memory_order_relaxed));
    if (!tableBytes || !fb) {
        return;
    }
    auto*    table       = reinterpret_cast<float*>(tableBytes);
    unsigned index       = *reinterpret_cast<unsigned const*>(fb + 0x57c);
    int const pct        = config::get().sr.scalePercent;
    float const want     = nr::srFactorForPercent(pct);
    unsigned const patched = gFbPatchedIndex.load(std::memory_order_relaxed);

    // Only move the scene factor once the DLSS side has actually rebuilt to the
    // target size; otherwise the two disagree for the frames in between (the
    // brief cut seen on 66->100). Follow targets Balanced, the engine's default.
    float const     targetFactor = (want > 0.0f) ? want : nr::srFactorForPercent(58);
    auto const      stats        = nr::nrPanelStats();
    unsigned const  outW         = stats.outputWidth;
    unsigned const  outH         = stats.outputHeight;
    if (outW < 64 || outH < 64) {
        return;
    }
    unsigned const desiredW = static_cast<unsigned>(
        std::lround(static_cast<double>(outW) * static_cast<double>(targetFactor))
    );
    unsigned const renderW = stats.renderWidth;
    if (renderW + 4 < desiredW || renderW > desiredW + 4) {
        return;
    }

    if (want <= 0.0f) {
        if (patched <= 4) {
            DWORD oldProtect = 0;
            if (::VirtualProtect(&table[patched], sizeof(float), PAGE_READWRITE, &oldProtect)) {
                float const orig = bitsToFloat(gFbPatchedOrigBits.load(std::memory_order_relaxed));
                table[patched]   = orig;
                DWORD ignored    = 0;
                ::VirtualProtect(&table[patched], sizeof(float), oldProtect, &ignored);
                gFbPatchedIndex.store(0xFFFFFFFFu, std::memory_order_relaxed);
                ND_DEBUG(
                    "[sr] fb factor table[{}] restored {:.3f}",
                    patched,
                    static_cast<double>(orig)
                );
            }
        }
        return;
    }
    if (index > 4) {
        return;
    }
    float* entry = &table[index];
    if (*entry == want) {
        return;
    }
    DWORD oldProtect = 0;
    if (!::VirtualProtect(entry, sizeof(float), PAGE_READWRITE, &oldProtect)) {
        return;
    }
    float const before = *entry;
    if (patched != index) {
        gFbPatchedOrigBits.store(floatToBits(before), std::memory_order_relaxed);
        gFbPatchedIndex.store(index, std::memory_order_relaxed);
    }
    *entry        = want;
    DWORD ignored = 0;
    ::VirtualProtect(entry, sizeof(float), oldProtect, &ignored);
    static std::atomic<std::uint64_t> lastLog{0};
    std::uint64_t const               now  = GetTickCount64();
    std::uint64_t                     prev = lastLog.load(std::memory_order_relaxed);
    if (now - prev >= 1000 && lastLog.compare_exchange_strong(prev, now)) {
        ND_DEBUG(
            "[sr] fb factor table[{}] {:.3f} -> {:.3f} ({}%)",
            index,
            static_cast<double>(before),
            static_cast<double>(want),
            pct
        );
    }
}

// Called every evaluation. Two different jobs:
//   * locate the factor table once (probeFrameBuilderFactor) - that is what makes
//     sr.scalePercent able to move the scene factor at all, so it must run in a
//     release build too. It is idempotent after the first success.
//   * report the frame builder's own numbers - a per-second developer line, so it
//     is compiled out of a release build together with its log line.
void logFrameBuilderState() {
    auto* fb = ::renderDragonFrameBuilder();
    if (!fb) {
#ifdef TEST
        utils::logger().info("[sr] frame builder = null");
#endif
        return;
    }
    probeFrameBuilderFactor(fb);
#ifdef TEST
    static std::atomic<std::uint64_t> last{0};
    std::uint64_t const               now  = GetTickCount64();
    std::uint64_t                     prev = last.load(std::memory_order_relaxed);
    if (now - prev < 1000 || !last.compare_exchange_strong(prev, now)) {
        return;
    }
    auto const res = fb->getRenderResolution();
    utils::logger().info(
        "[sr] fb render={}x{} factor={:.3f} enabled={} info={}",
        res.x,
        res.y,
        static_cast<double>(fb->getUpscalingFactor()),
        fb->isUpscalingEnabled(),
        std::string(fb->getUpscalingInfo())
    );
#endif
}

NgxEvalFn   gNgxEvalOriginal   = nullptr;
NgxCreateFn gNgxCreateOriginal = nullptr;
int         ngxEvaluateDetour(void* cmdList, void* handle, void const* params, void* callback, void* userData) {
    if (!gActive.load(std::memory_order_relaxed)) {
        return gNgxEvalOriginal ? gNgxEvalOriginal(cmdList, handle, params, callback, userData) : 0;
    }
    auto const n = gFrame.fetch_add(1, std::memory_order_relaxed) + 1;
    // The panel's "Apply" can flip this without a restart, and the flag gates both
    // NR itself and the diagnostic window schedule, so read it per frame. A model
    // that load() could not materialise also keeps NR off: only NR is unavailable
    // then, and creating a feature the NGX core has no model for would only fail.
    gNrEnabled      = config::nrActive(gInWorld.load(std::memory_order_relaxed)) && nr::modelAvailable();
    // Turning NR off (panel Apply or the in-game hotkey) has to give the engine its own
    // Color back: the parameter object may still be handing out our composited
    // texture. One call on the falling edge, using the resource remembered at the first
    // swap (docs/L 1.5).
    static bool nrWasEnabled = false;
    if (!gNrEnabled && nrWasEnabled) {
        nr::nrRestoreEngineColor(const_cast<void*>(params), nullptr);
    }
    nrWasEnabled = gNrEnabled;
    void*    color  = nullptr;
    void*    depth  = nullptr;
    void*    mv     = nullptr;
    void*    out    = nullptr;
    unsigned width  = 0;
    unsigned height = 0;

    if (validParamObj(const_cast<void*>(params))) {
        NgxParamProbe probe{const_cast<void*>(params)};
        color  = probe.resAny("Color");
        depth  = probe.resAny("Depth");
        mv     = probe.resAny("MotionVectors");
        out    = probe.resAny("Output");
        width  = probe.u32("Width");
        height = probe.u32("Height");
        // The panel's monitor must not depend on NR being alive: publish the engine's
        // own render/output sizes every frame, before any decision about NR.
        nr::nrPublishEngineFrame(width, height, out);
#ifdef TEST
        watchResource("Color", color);
        watchResource("Depth", depth);
        watchResource("MotionVectors", mv);
        watchResource("Output", out);

        if (n % 600 == 0) {
            describeNow("Color", color);
            describeNow("Depth", depth);
            describeNow("MotionVectors", mv);
            describeNow("Output", out);
        }

        // Diagnostic readback: dump the DLSS input and output once, then write them
        // as BMP next to the executable. Only meaningful inside a world - RT is off
        // in the main menu, where Color is entirely zero. Off with kNrDumps: every
        // shrink flash in EXP-0147 landed on a dump frame (window #0 dumps at
        // 0:25, color_dump at 1:12, output_dump at 1:19).
        if (kNrDumps && n == 2400) {
            nr::queueColorDump(cmdList, color, "color_dump.bmp");
        } else if (kNrDumps && n == 2600) {
            float         peak = -1.0f;
            std::uint32_t nz   = 0;
            if (nr::flushColorDump(&peak, &nz)) {
                ND_DEBUG("[dump] color_dump.bmp written max={} nz={}", peak, nz);
            }
        } else if (kNrDumps && n == 2800) {
            nr::queueColorDump(cmdList, out, "output_dump.bmp");
        } else if (kNrDumps && n == 3000) {
            float         peak = -1.0f;
            std::uint32_t nz   = 0;
            if (nr::flushColorDump(&peak, &nz)) {
                ND_DEBUG("[dump] output_dump.bmp written max={} nz={}", peak, nz);
            }
        }
#endif
    }

    // Read-only engine-SR view: wrap the optimal-settings callback (idempotent)
    // and publish what the engine's own upscaling is configured with. This runs
    // with NR off too, and it never changes a value - only observes.
    nr::srInstallCallback(const_cast<void*>(params));
    nr::srReadEngineParams(const_cast<void*>(params));
    // Push the configured quality/factor into the renderer's requested fields;
    // unlike the per-rebuild context copy this runs every evaluation, so the
    // engine's sizing function can notice the change on its next pass.
    nr::srDriveEngineRequest();
    driveFrameBuilderFactor();
    logFrameBuilderState();

    // ---- stage 2: NR (docs/N placement axis) -------------------------------
    // Two mutually exclusive sides: before the engine's upscaler (Color -> NR ->
    // DLSS) and after it (DLSS -> NR -> Output). Only *recording* moves; creation,
    // window bookkeeping and the dumps are shared.
    bool     nrInWindow  = false;
    bool     nrReplace   = false;
    bool     nrReady     = false;
    bool     nrReset     = false;
    int      nrPlacement = 0;
    unsigned nrGuideW    = 0;
    unsigned nrGuideH    = 0;

    // Record + TEST dumps + window report. Called before the engine's own
    // EvaluateFeature for placement 0 and after it for placement 1.
    auto recordNrFrame = [&]() {
#ifdef TEST
        if (gNrToneDumpFrame && n >= gNrToneDumpFrame + 2) {
            unsigned written = 0;
            for (int slot = 0; slot < 4; ++slot) {
                float         peak = -1.0f;
                std::uint32_t nz   = 0;
                if (nr::flushColorDumpN(slot, &peak, &nz)) written |= 1u << slot;
            }
            ND_DEBUG("[nr] tone dump done tick={} f={} written={:#x}", gNrToneDumpTick, gNrToneDumpFrame, written);
            gNrToneDumpFrame = 0;
            gNrToneDumpTick  = 0;
        }
        if (!gNrToneDumpFrame && !nrInWindow && nrReplace && gNrToneDumpRequested.load(std::memory_order_acquire)) {
            void* base = nrPlacement == 0 ? color : out;
            if (base && nr::nrEncodedColorResource() && nr::nrOutputResource()) {
                gNrToneDumpRequested.exchange(false, std::memory_order_acq_rel);
                gNrToneDumpTick  = GetTickCount64();
                gNrToneDumpFrame = n;
                char name[96];
                nrToneDumpName(name, sizeof(name), gNrToneDumpTick, "base");
                nr::queueColorDumpN(3, cmdList, base, name, 0);
                ND_DEBUG("[nr] tone dump begin tick={} f={} placement={}", gNrToneDumpTick, n, nrPlacement);
            }
        }
#endif
        bool const timed = nrInWindow || nrReplace;
        if (timed) {
            nr::nrStampBegin(cmdList, n, 0);
        }
#ifdef TEST
        // After placement writes into the engine's Output inside nrRecord, so the
        // dump block below would capture the *already composited* frame as "base".
        // Take the pre-NR Output here; fed vs base is then a real same-frame diff.
        if (nrPlacement == 1 && nrInWindow && n == gNrDumpFrame + 2) {
            char name[64];
            nrDumpName(name, sizeof(name), "base", gNrWindowIndex);
            nr::queueColorDumpN(3, cmdList, const_cast<void*>(out), name, 0);
        }
#endif
        // The MV texture and its scale belong together. The RT path stores
        // normalized vectors and writes MV.Scale = Width/Height; the VV path
        // prepares pixel vectors and writes MV.Scale = 1. Read the scale the DLSS
        // evaluate itself uses instead of assuming RT's convention (EXP-0088: the
        // width/height fallback multiplied VV's pixel vectors by 1280 again, which
        // only shows while moving).
        float mvScaleX = static_cast<float>(width);
        float mvScaleY = static_cast<float>(height);
        if (validParamObj(const_cast<void*>(params))) {
            NgxParamProbe scaleProbe{const_cast<void*>(params)};
            float const   sx = scaleProbe.f32("MV.Scale.X");
            float const   sy = scaleProbe.f32("MV.Scale.Y");
            if (sx > 0.0f) mvScaleX = sx;
            if (sy > 0.0f) mvScaleY = sy;
        }
        // NR's guide depth is the very buffer DLSS reads, so its DepthInverted has to
        // be what this parameter object declares, not a literal. On the engine path
        // (RT) the engine declares it; on VV our own create flags do.
        int       nrDepthSource   = 2;
        int const nrDepthInverted = declaredDepthInverted(const_cast<void*>(params), &nrDepthSource);
        [[maybe_unused]] bool const recorded = nr::nrRecord(
            cmdList,
            nrPlacement == 0 ? color : out,
            depth,
            mv,
            nrGuideW,
            nrGuideH,
            mvScaleX,
            mvScaleY,
            nrDepthInverted,
            nrReset,
            nrReplace ? const_cast<void*>(params) : nullptr,
            const_cast<void*>(out),
            n
        );
#ifdef TEST
        if (gNrToneDumpFrame == n) {
            char name[96];
            nrToneDumpName(name, sizeof(name), gNrToneDumpTick, "color_ref");
            nr::queueColorDumpN(0, cmdList, nr::nrEncodedColorResource(), name, 1);
            nrToneDumpName(name, sizeof(name), gNrToneDumpTick, "nr2");
            nr::queueColorDumpN(1, cmdList, nr::nrOutputResource(), name, 1);
            if (void* fed = nr::nrFedResource()) {
                nrToneDumpName(name, sizeof(name), gNrToneDumpTick, "fed");
                nr::queueColorDumpN(2, cmdList, fed, name, nr::nrFedDomain() == 1 ? 1 : 0);
            } else {
                ND_DEBUG("[nr] tone dump tick={} has no fed resource", gNrToneDumpTick);
            }
        }
#endif
        if (timed) {
            nr::nrStampEnd(cmdList, n, 0);
        }
        // Window-start snapshot: the sizes DLSS is about to read and the depth
        // convention the parameter object declares. Diagnostic only (no value is
        // written), so a release build compiles it out together with its lines.
#ifdef TEST
        // Keyed on the window index, not on `nrReset`: reset fires only on
        // world/size changes, which is why EXP-0109 never printed it.
        static int loggedWindow = -2;
        if (gNrWindowIndex >= 0 && gNrWindowIndex != loggedWindow) {
            loggedWindow = gNrWindowIndex;
            static char const* const kDepthSource[] = {"param", "create-flag", "default"};
            ND_DEBUG(
                "[nr] 窗口 #{} 首帧 f={} placement={} 指南={}x{} 引擎渲染={}x{} recorded={}"
                "（depthInverted={} source={}）",
                gNrWindowIndex,
                n,
                nrPlacement == 1 ? "after" : "before",
                nrGuideW,
                nrGuideH,
                width,
                height,
                recorded,
                nrDepthInverted,
                kDepthSource[nrDepthSource < 0 || nrDepthSource > 2 ? 2 : nrDepthSource]
            );
            // What DLSS is about to sample: nrRecord pointed the parameter object's
            // Color at NR's composed texture. That allocation is "grow only", so after
            // a window shrink it can be larger than the guide (nr.md §7.6), and this
            // path writes no subrect key at all - hence `subrect=none` (EXP-0110).
            unsigned fedW      = 0;
            unsigned fedH      = 0;
            unsigned fedFormat = 0;
            bool const fed     = nr::nrFedExtent(&fedW, &fedH, &fedFormat);
            utils::logger().info(
                "[nr] size: guide={}x{} fed={}x{} fmt={} oversized={} subrect=none",
                nrGuideW,
                nrGuideH,
                fed ? fedW : 0u,
                fed ? fedH : 0u,
                fed ? fedFormat : 0u,
                (fed && (fedW > nrGuideW || fedH > nrGuideH)) ? 1 : 0
            );
        }
#endif

#ifdef TEST
            if (nrInWindow && n == gNrDumpFrame) {
                char name[64];
                nrDumpName(name, sizeof(name), "nr_dump", gNrWindowIndex);
                if (nr::nrEncodedColorResource()) {
                    // Encoder active: both images are display-referred already.
                    nr::queueColorDumpEncoded(cmdList, nr::nrOutputResource(), name);
                } else {
                    nr::queueColorDumpLinear(cmdList, nr::nrOutputResource(), name);
                }
            } else if (nrInWindow && n == gNrDumpFrame + 2) {
                char          name[64];
                float         peak = -1.0f;
                std::uint32_t nz   = 0;
                if (nr::flushColorDump(&peak, &nz)) {
                    nrDumpName(name, sizeof(name), "nr_dump", gNrWindowIndex);
                    ND_DEBUG("[nr] dump {} written max={} nz={}", name, peak, nz);
                }
                nrDumpName(name, sizeof(name), "color_ref", gNrWindowIndex);
                nr::queueColorDumpEncoded(cmdList, nr::nrEncodedColorResource(), name);
                // Everything the upscaler touches, captured on THIS ONE frame so the
                // comparison does not silently depend on the camera standing still:
                //   0 color_ref (network input)  1 nr2 (network output)
                //   2 fed       (what DLSS reads) 3 base (engine's own Color)
                nrDumpName(name, sizeof(name), "nr2", gNrWindowIndex);
                nr::queueColorDumpN(1, cmdList, nr::nrOutputResource(), name, 1);
                if (void* fed = nr::nrFedResource()) {
                    nrDumpName(name, sizeof(name), "fed", gNrWindowIndex);
                    nr::queueColorDumpN(2, cmdList, fed, name, nr::nrFedDomain() == 1 ? 1 : 0);
                }
                nrDumpName(name, sizeof(name), "base", gNrWindowIndex);
                nr::queueColorDumpN(3, cmdList, nrPlacement == 0 ? const_cast<void*>(color) : const_cast<void*>(out), name, 0);
            } else if (nrInWindow && n == gNrDumpFrame + 4) {
                char          name[64];
                float         peak    = -1.0f;
                std::uint32_t nz      = 0;
                char const*   tags[4] = {"color_ref", "nr2", "fed", "base"};
                for (int slot = 0; slot < 4; ++slot) {
                    peak = -1.0f;
                    nz   = 0;
                    if (nr::flushColorDumpN(slot, &peak, &nz)) {
                        nrDumpName(name, sizeof(name), tags[slot], gNrWindowIndex);
                        ND_DEBUG("[nr] dump {} written max={} nz={}", name, peak, nz);
                    }
                }
            } else if (nrInWindow && n == gNrDumpFrame + 6) {
                // out_after was queued right after the engine's evaluate: if it
                // equals nr_dump the upscaler really ran on the NR result.
                char          name[64];
                float         peak = -1.0f;
                std::uint32_t nz   = 0;
                if (nr::flushColorDump(&peak, &nz)) {
                    nrDumpName(name, sizeof(name), "out_after", gNrWindowIndex);
                    ND_DEBUG("[nr] dump {} written max={} nz={}", name, peak, nz);
                }
            } else if (nrInWindow && n == gNrDumpFrame + 10) {
                char          name[64];
                float         peak = -1.0f;
                std::uint32_t nz   = 0;
                if (nr::flushColorDump(&peak, &nz)) {
                    nrDumpName(name, sizeof(name), "out_b", gNrWindowIndex);
                    ND_DEBUG("[nr] dump {} written max={} nz={}", name, peak, nz);
                }
            } else if (nrInWindow && n == gNrDumpFrame + 14) {
                char          name[64];
                float         peak = -1.0f;
                std::uint32_t nz   = 0;
                if (nr::flushColorDump(&peak, &nz)) {
                    nrDumpName(name, sizeof(name), "sr_dump", gNrWindowIndex);
                    ND_DEBUG("[nr] dump {} written max={} nz={}", name, peak, nz);
                }
            } else if (nrInWindow && n == gNrDumpFrame + 34) {
                // Same two resources as the +2 pair, ~32 frames later. If the encoder
                // output is identical here while the camera moved, the network's input
                // is frozen - which is what "NR is not real time" would look like.
                char name[64];
                nrDumpName(name, sizeof(name), "color_ref2", gNrWindowIndex);
                nr::queueColorDumpN(0, cmdList, nr::nrEncodedColorResource(), name, 1);
                nrDumpName(name, sizeof(name), "nr3", gNrWindowIndex);
                nr::queueColorDumpN(1, cmdList, nr::nrOutputResource(), name, 1);
            } else if (nrInWindow && n == gNrDumpFrame + 36) {
                char          name[64];
                float         peak    = -1.0f;
                std::uint32_t nz      = 0;
                char const*   tags[2] = {"color_ref2", "nr3"};
                for (int slot = 0; slot < 2; ++slot) {
                    peak = -1.0f;
                    nz   = 0;
                    if (nr::flushColorDumpN(slot, &peak, &nz)) {
                        nrDumpName(name, sizeof(name), tags[slot], gNrWindowIndex);
                        ND_DEBUG("[nr] dump {} written max={} nz={}", name, peak, nz);
                    }
                }
            }
#endif

        if (gNrWindowOpen && n >= gNrWindowEnd && !gNrReportAt) {
            gNrReportAt = n + kNrReportTail;
        }
        if (gNrReportAt && n >= gNrReportAt) {
            gNrReportAt   = 0;
            gNrWindowOpen = false;
            nr::nrStampTick(n);
            ND_DEBUG("[nr] 窗口 #{} 统计：", gNrWindowIndex);
            nr::nrStampReport();
            nr::nrStampReset();
        }
    };

    // Needed both to rebuild (fence before releasing the old feature) and to unload,
    // so it is refreshed every frame whether NR is enabled or not.
    nr::nrSetGameQueue(ui::overlayGameQueue());
    // Timestamps are engine infrastructure, not NR's: create them on the first
    // evaluation so the engine's own DLSS time is measurable with NR off.
    nr::nrEnsureStamps(cmdList);
    if (nr::nrTakeUnloadRequest()) {
        // Only "Save as default" with NR off asks for this (Menu::applyDraft(true)):
        // the feature, its textures and the 264 MB model are released. "Apply" leaves
        // them resident so toggling NR while tuning stays instant.
        nr::nrUnload();
        gNrStartTried = false;
    }
    // "Configured · never created" had no evidence at all in a release build: every
    // line between here and nrCreate was TEST-only, so a log could not say whether NR
    // never asked or asked and failed (EXP-0117, 2026-10-31: a 5090 sat on the panel's
    // "已配置 · 未创建" with no [nr] line anywhere). These six inputs are the whole
    // gate, so one info line per distinct blocker answers it. The all-good state is
    // not logged here - that is the create call, which has its own stage pair.
    if (gNrEnabled && !gNrStartTried) {
        bool const     paramsOk = validParamObj(const_cast<void*>(params));
        unsigned const mask     = (color ? 1u : 0u) | (depth ? 2u : 0u) | (mv ? 4u : 0u) | (out ? 8u : 0u)
                            | ((width && height) ? 16u : 0u);
        unsigned const  state    = mask | (paramsOk ? 0u : 0x100u);
        static unsigned reported = ~0u;
        if (state != 0x1Fu && state != reported) {
            reported = state;
            char size[32]{};
            std::snprintf(size, sizeof(size), "%ux%u", width, height);
            neurodragon::log::write(
                0,
                "nr.info.gate"_tr(
                    paramsOk ? "ok" : "invalid",
                    color ? "ok" : "-",
                    depth ? "ok" : "-",
                    mv ? "ok" : "-",
                    out ? "ok" : "-",
                    size
                )
            );
        }
    }
    if (gNrEnabled && validParamObj(const_cast<void*>(params))) {
        // Entering/leaving a world only restarts the window schedule: the menu's
        // frames must not consume the ten slots.
        if (gRestartWindows.exchange(false, std::memory_order_relaxed)) {
            gWindowAnchor  = n;
            gNrWindowIndex = -1;
            gNrWindowOpen  = false;
            gNrReportAt    = 0;
            // Entering/leaving a world invalidates the temporal history: both NR and
            // the engine DLSS get one Reset=1. This replaces the old window-start
            // reset, which fired on the diagnostic schedule instead of on an event.
            nr::nrRequestReset();
            ND_DEBUG("[nr] 窗口重新锚定 f={}（此前窗口全部作废）", n);
        }

        // No "wait until the level settles" gate: the moment the engine hands over
        // real Color/Depth/MV/Output resources, NR is created. The configured
        // placement decides which resource sizes the feature (docs/N).
        if (!gNrStartTried && color && depth && mv && out && width && height) {
            gNrStartTried = true;
            gWindowAnchor = n;
            nr::nrCreate(
                cmdList,
                color,
                width,
                height,
                out,
                config::get().nr.placement,
                const_cast<void*>(params),
                reinterpret_cast<void*>(gNgxCreateOriginal),
                reinterpret_cast<void*>(gNgxEvalOriginal)
            );
        }

        if (gNrStartTried) {
            if (!gNrWindowOpen && gNrWindowIndex + 1 < kNrWindows
                && n >= gWindowAnchor + static_cast<std::uint64_t>(gNrWindowIndex + 1) * kNrWindowSpacing) {
                ++gNrWindowIndex;
                gNrWindowOpen  = true;
                gNrWindowStart = n;
                gNrWindowEnd   = n + kNrWindowLength;
                gNrDumpFrame   = kNrDumps ? n + 30 : kNoDumpFrame;
                nr::nrSetWindowIndex(gNrWindowIndex);
                if (kNrDumps) {
                    ND_DEBUG(
                        "[nr] 窗口 #{} 开始 f={}..{}，dump 于 {}（每次求值都合成，窗口只影响计时/dump）",
                        gNrWindowIndex,
                        gNrWindowStart,
                        gNrWindowEnd - 1,
                        gNrDumpFrame
                    );
                } else {
                    ND_DEBUG(
                        "[nr] 窗口 #{} 开始 f={}..{}，dump 关闭（EXP-0147）",
                        gNrWindowIndex,
                        gNrWindowStart,
                        gNrWindowEnd - 1
                    );
                }
            }

            nrInWindow = gNrWindowOpen && n >= gNrWindowStart && n < gNrWindowEnd;
            // No "evaluate only" mode any more: NR records every in-world frame so
            // the picture can be judged by eye; only timing/dump stay windowed.
            // The ladder's NoNr/EngineTaau rungs set the bypass: no composite, no
            // rebuild, Color stays whatever the caller set.
            bool const bypass = nr::nrBypass();
            nrReplace          = !bypass && nr::nrReplaceContinuous();
            if (bypass) {
                nrInWindow = false;
            }
            // Follow the engine's sizes and the configured placement before
            // recording. A window resize, an upscaling-quality change or a
            // placement switch rebuilds the feature here (no-op on ordinary frames).
            bool sizeOk = false;
            if (nr::nrIsCreated() && !bypass) {
                sizeOk =
                    nr::nrEnsureRenderSize(cmdList, color, width, height, out, config::get().nr.placement);
            }
            nrPlacement = nr::nrPlacement();
            // A placement switch needs both temporal chains wiped: the feature was
            // rebuilt for a different domain and the old history is meaningless. The
            // before -> after direction also hands the engine's Color pointer back.
            static int lastPlacement = -1;
            if (nrPlacement != lastPlacement) {
                if (lastPlacement == 0) {
                    nr::nrRestoreEngineColor(const_cast<void*>(params), nullptr);
                }
                nr::nrRequestReset();
                nr::nrNotifyLevelLoaded();
                lastPlacement = nrPlacement;
                ND_DEBUG(
                    "[nr] placement 切换 → {}（重建 + 双侧 Reset）",
                    nrPlacement == 1 ? "after" : "before"
                );
            }
            if ((nrInWindow || nrReplace) && sizeOk) {
                auto const mvInfo = nr::describe(mv);
                nrGuideW          = mvInfo.width ? static_cast<unsigned>(mvInfo.width) : width;
                nrGuideH          = mvInfo.height ? static_cast<unsigned>(mvInfo.height) : height;
                // The diagnostic window is timing/dump bookkeeping, not a temporal
                // event. Resetting NR at every window start wiped its history about
                // once every 600 evaluations, which the VV product path shows as a
                // visible flash (EXP-0085). Real resets come from level changes and
                // the explicit reset hotkey below.
                nrReset = false;
                nrReady = true;
            }
            if (nrPlacement == 0 && nrReady) {
                recordNrFrame();
            }
        }
    }

    // The upscaler's cost is a measurement, not a diagnostic: stamp every evaluation
    // this detour forwards, from the first frames after the world loads - no NR window,
    // no Replace mode and no open panel required (the numbers exist whether or not
    // anyone is looking at them). In VV this same detour is the only NGX evaluate in the
    // process: the call it sees there is our own DLSS-SR evaluate (sr::OwnEvaluateScope),
    // which *is* the upscaler on that backend; TAAU stamps itself in
    // VvProbe::drawIndexedInstancedDetour whenever TAAU is the one that ran.
    nr::nrStampBegin(cmdList, n, 1);
    int const result = gNgxEvalOriginal ? gNgxEvalOriginal(cmdList, handle, params, callback, userData) : 0;
    // Engine SR health (docs/K §2.2 ③): the panel counts evaluations and failures,
    // so "SR stopped running" has a number behind it instead of a log hunt.
    nr::srReportEvaluation(result);
    // The engine's own DLSS timing ends before anything of ours is recorded after it.
    nr::nrStampEnd(cmdList, n, 1);
    // After placement (docs/N): the engine's DLSS just wrote the display-sized
    // Output, so this is the only correct point for NR to read it. Before
    // placement already recorded inside the block above, ahead of this call.
    if (nrPlacement == 1 && nrReady) {
        recordNrFrame();
    }
#ifdef TEST
    if (gNrEnabled && gNrWindowOpen && gFrame.load(std::memory_order_relaxed) == gNrDumpFrame + 4) {
        // The engine's own Output, right after its DLSS ran: this is the proof
        // that the swap reached the upscaler (route A) - or, in the after
        // placement, that NR's write-back landed on it.
        char name[64];
        nrDumpName(name, sizeof(name), "out_after", gNrWindowIndex);
        nr::queueColorDumpLinear(cmdList, const_cast<void*>(out), name);
    } else if (gNrEnabled && gNrWindowOpen && gFrame.load(std::memory_order_relaxed) == gNrDumpFrame + 8) {
        // Second sample a few frames later: if it is identical to out_after the
        // engine stopped refreshing its Output (frozen picture).
        char name[64];
        nrDumpName(name, sizeof(name), "out_b", gNrWindowIndex);
        nr::queueColorDumpLinear(cmdList, const_cast<void*>(out), name);
    }
#endif

    // Harvests whatever was recorded (the ring is a no-op while inactive); not tied
    // to NR being enabled, because the engine's own samples still have to be read.
    nr::nrStampTick(n);

    // Engine SR post-process (docs/K §2.2 ①): RCAS sharpening of the frame the
    // engine's DLSS just wrote, recorded on the same command list so it lands after
    // the upscale and before the engine's colour grading/UI composition. Only on a
    // successful evaluation: a failed one leaves the previous Output in place, and
    // sharpening that every frame would stack artifacts.
    //
    // VV's own DLSS evaluate passes through this same hook, but that path owns the
    // output texture and its state, so its sharpening is recorded there instead
    // (vv::sr -> sr::recordSharpeningInto). Running this branch on it would declare
    // an engine state the resource is not in.
    if (result == 1 && out && !sr::insideOwnEvaluate()) {
        sr::recordSharpening(cmdList, out, n);
    }

    if (n <= 3 || n % 600 == 0) {
        ND_DEBUG(
            "[eval] f={} tid={} cl={:#x} h={:#x} {}x{} c={:#x} d={:#x} mv={:#x} o={:#x} ret={:#x}",
            n,
            GetCurrentThreadId(),
            reinterpret_cast<std::uintptr_t>(cmdList),
            reinterpret_cast<std::uintptr_t>(handle),
            width,
            height,
            reinterpret_cast<std::uintptr_t>(color),
            reinterpret_cast<std::uintptr_t>(depth),
            reinterpret_cast<std::uintptr_t>(mv),
            reinterpret_cast<std::uintptr_t>(out),
            static_cast<unsigned>(result)
        );
    }
    unsigned const diagState = (color ? 1u : 0u) | (depth ? 2u : 0u) | (mv ? 4u : 0u) | (out ? 8u : 0u)
                             | ((width && height) ? 16u : 0u)
                             | (validParamObj(const_cast<void*>(params)) ? 0x100u : 0u)
                             | (gNrEnabled ? 0x200u : 0u) | (gNrStartTried ? 0x400u : 0u);
    gNrDiagState.store(diagState, std::memory_order_relaxed);
    return result;
}

int ngxCreateDetour(void* cmdList, int feature, void* params, void** handle) {
#if defined(TEST)
    // Which engine function drives the rebuild? The caller chain answers it
    // without guessing, and a direct call becomes possible once it is known.
    {
        void*                frames[8]{};
        USHORT const         depth = ::CaptureStackBackTrace(0, 8, frames, nullptr);
        auto const           base  = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
        char                 text[256]{};
        int                  used = 0;
        for (USHORT i = 0; i < depth && used < 200; ++i) {
            used += std::snprintf(
                text + used,
                sizeof(text) - static_cast<std::size_t>(used),
                " exe+%llx",
                static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(frames[i]) - base)
            );
        }
        utils::logger().info("[sr] create stack:{}", text);
    }
#endif
    // Preset and sharpness have to be in the parameter object before NGX reads
    // it, so they are applied on the way in, not after the create.
    nr::srApplyCreateOverrides(params, feature);
    int const result = gNgxCreateOriginal ? gNgxCreateOriginal(cmdList, feature, params, handle) : 0;
    // The engine hands its parameter object to CreateFeature; wrapping the
    // optimal-settings callback here is what makes later size changes visible.
    if (result == 1) {
        nr::srInstallCallback(params);
    }
    if (!gActive.load(std::memory_order_relaxed)) {
        return result;
    }
    ND_DEBUG(
        "[create-export] feature={} ret={:#x} handle={:#x}",
        feature,
        static_cast<unsigned>(result),
        handle ? reinterpret_cast<std::uintptr_t>(*handle) : std::uintptr_t{0}
    );
    return result;
}

// NVSDK_NGX_D3D12_GetCapabilityParameters / GetParameters: the engine's parameter
// object appears here first. Wrapping the optimal-settings callback at this point
// means the engine's own render-size computation already calls our copy.
using NgxParamsFn         = int (*)(void** params);
NgxParamsFn gNgxGetCapsOriginal   = nullptr;
NgxParamsFn gNgxGetParamsOriginal = nullptr;

int ngxGetCapsDetour(void** params) {
    int const result = gNgxGetCapsOriginal ? gNgxGetCapsOriginal(params) : 0;
    if (result == 1 && params) {
        nr::srInstallCallback(*params);
    }
    return result;
}

int ngxGetParamsDetour(void** params) {
    int const result = gNgxGetParamsOriginal ? gNgxGetParamsOriginal(params) : 0;
    if (result == 1 && params) {
        nr::srInstallCallback(*params);
    }
    return result;
}

// Which DLSS runtime the engine actually loaded, and from where (docs/K §2.2 ④):
// with a swapped nvngx_dlss.dll, "it works" and "the engine ignored the file and
// used something else" look identical in every other line. Size is logged instead
// of the version resource so this needs no extra import library: 310.5.3 is
// 54,779,504 bytes, 310.9.1 is 58,956,912.
void logDlssRuntime() {
    HMODULE const module = ::GetModuleHandleW(L"nvngx_dlss.dll");
    if (!module) {
        return;
    }
    wchar_t path[MAX_PATH]{};
    if (::GetModuleFileNameW(module, path, MAX_PATH) == 0) {
        return;
    }
    ULONGLONG size = 0;
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (::GetFileAttributesExW(path, GetFileExInfoStandard, &attributes)) {
        size = (static_cast<ULONGLONG>(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
    }
    char utf8[MAX_PATH * 4]{};
    ::WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8, static_cast<int>(sizeof(utf8)), nullptr, nullptr);
    utils::logger().info("[sr] DLSS runtime: {} ({} bytes)", utf8, size);
}

// Hooking must not run inside a LoadLibrary detour (loader lock), so a watcher
// thread installs these once both modules are resident.
void hookNgxExports() {
    auto* core = GetModuleHandleW(L"_nvngx.dll");
    if (!core) {
        ND_DEBUG("[ngx] core not loaded yet, retrying");
        return;
    }
    struct Entry {
        char const* name;
        void*       detour;
        void**      original;
        bool        required = true;
    };
    Entry const entries[] = {
        {"NVSDK_NGX_D3D12_EvaluateFeature",
         reinterpret_cast<void*>(&ngxEvaluateDetour),
         reinterpret_cast<void**>(&gNgxEvalOriginal)  },
        {"NVSDK_NGX_D3D12_CreateFeature",
         reinterpret_cast<void*>(&ngxCreateDetour),
         reinterpret_cast<void**>(&gNgxCreateOriginal)},
        // Optional: only the SR read-out needs them, and a core without them must
        // not turn into a "missing export" error line.
        {"NVSDK_NGX_D3D12_GetCapabilityParameters",
         reinterpret_cast<void*>(&ngxGetCapsDetour),
         reinterpret_cast<void**>(&gNgxGetCapsOriginal),
         false                                        },
        {"NVSDK_NGX_D3D12_GetParameters",
         reinterpret_cast<void*>(&ngxGetParamsDetour),
         reinterpret_cast<void**>(&gNgxGetParamsOriginal),
         false                                        },
    };
    for (auto const& e : entries) {
        auto* target = reinterpret_cast<void*>(GetProcAddress(core, e.name));
        if (!target) {
            if (e.required) {
                neurodragon::log::write(2, "nr.error.missingExport"_tr(e.name));
            } else {
                ND_DEBUG("[ngx] optional export {} not found", e.name);
            }
            continue;
        }
        // Same reasoning as hookInitOn: never suspend threads from the watcher.
        if (ll::memory::hook(
                target,
                e.detour,
                e.original,
                ll::memory::HookPriority::Normal,
                false /* suspendThreads */
            )
            == 0) {
            if (gHookCount < 6) {
                gHookRecords[gHookCount].target = target;
                gHookRecords[gHookCount].detour = e.detour;
                ++gHookCount;
            }
            ND_DEBUG("[ngx] hooked {} @ {:#x}", e.name, reinterpret_cast<std::uintptr_t>(target));
        } else {
            neurodragon::log::write(2, "nr.error.hookFailed"_tr(e.name));
        }
    }
    ND_DEBUG(
        "[ngx] originals create={:#x} eval={:#x}",
        reinterpret_cast<std::uintptr_t>(gNgxCreateOriginal),
        reinterpret_cast<std::uintptr_t>(gNgxEvalOriginal)
    );
    logDlssRuntime();
}

// ---------------------------------------------------------------------------
// Engine upscaling-configuration hook (release).
//
// The engine copies the frame's upscaling parameters into the renderer once per
// frame (base+0xdfc53c0). Rewriting the frame context *before* that copy is the
// lever that moves the world render rect above the 58% Balanced factor without
// touching the window or the swapchain; with the config overrides at 0 the
// detour is a pure read-out. The signature is the function prologue (unique in
// 1.26.51.01) and a lookup failure only disables the overrides.
// ---------------------------------------------------------------------------
namespace srsig {
inline ll::memory::Signature const kFrameContext = ll::memory::Signature::parse(
    "41 56 56 57 53 48 83 EC 28 48 89 CE 80 B9 78 5E 16 04 01 75 59 8B 46 50"
);
}

using SrFrameContextFn = void (*)(void*, void*, void*, void*);
SrFrameContextFn gSrFrameContextOriginal = nullptr;

void srFrameContextDetour(void* engine, void* ctx, void* arg3, void* arg4) {
    nr::srDriveFrameContext(engine, ctx);
    if (gSrFrameContextOriginal) {
        gSrFrameContextOriginal(engine, ctx, arg3, arg4);
    }
}

bool installSrFrameContextHook() {
    void* target = ll::memory::SignatureView{srsig::kFrameContext}.resolve(true);
    if (!target) {
        utils::logger().error("[sr] frame-context signature not found; engine overrides disabled");
        nr::srSetFrameContextHook(false);
        return false;
    }
    if (ll::memory::hook(
            target,
            reinterpret_cast<void*>(&srFrameContextDetour),
            reinterpret_cast<void**>(&gSrFrameContextOriginal),
            ll::memory::HookPriority::Normal,
            true
        )
        != 0) {
        utils::logger().error("[sr] frame-context hook failed");
        nr::srSetFrameContextHook(false);
        return false;
    }
    ND_DEBUG("[sr] frame-context hook @ {:#x}", reinterpret_cast<std::uintptr_t>(target));
    nr::srSetFrameContextHook(true);
    return true;
}

void startWatcher() {
    gWatcherThread = std::thread([] {
        // Phase 1: hook the Init entries on whichever NGX module shows up first
        // (the app-facing shim and the core are separate modules).
        for (int i = 0; i < 4000 && !gWatcherStop.load(std::memory_order_relaxed); ++i) {
            if (HMODULE shim = GetModuleHandleW(L"nvngx.dll"); shim) {
                hookInitOn(shim, "nvngx.dll");
            }
            if (HMODULE core = GetModuleHandleW(L"_nvngx.dll"); core) {
                hookInitOn(core, "_nvngx.dll");
            }
            if (gInitHooked.load(std::memory_order_relaxed)) {
                break;
            }
            std::this_thread::sleep_for(1ms);
        }
        for (int i = 0; i < 3000; ++i) {
            if (gWatcherStop.load(std::memory_order_relaxed) || gNgxHooked.load(std::memory_order_relaxed)) {
                break;
            }
            if (GetModuleHandleW(L"_nvngx.dll") && GetModuleHandleW(L"nvngx_dlss.dll")) {
                std::this_thread::sleep_for(150ms);
                ensureNgxHooks();
                break;
            }
            std::this_thread::sleep_for(20ms);
        }

        // Phase 3: the UI overlay needs the game window (and, on D3D12, the game's
        // command queue). If enable() ran before either existed, keep trying here
        // instead of leaving the panel unavailable for the whole session.
        for (int i = 0; i < 240 && !gWatcherStop.load(std::memory_order_relaxed); ++i) {
            if (ui::Overlay::getInstance().isInstalled()) return;
            if (ui::Overlay::getInstance().install()) return;
            std::this_thread::sleep_for(250ms);
        }
    });
}

} // namespace

bool ensureNgxHooks() {
    if (gNgxHooked.load(std::memory_order_relaxed)) {
        return true;
    }
    if (!GetModuleHandleW(L"_nvngx.dll")) {
        return false;
    }
    if (gNgxHooked.exchange(true)) {
        return true;
    }
    hookNgxExports();
    return true;
}

bool install() {
    // Pin this module for the process lifetime. Unhooking while another thread is
    // inside one of our detours leaves it returning into freed trampoline memory
    // (0xC000001D, 2026-10-21), and the only safe alternative is to never unload
    // the code the hooks jump to. Disable therefore *soft-disables*: the detours
    // stay installed and pass straight through.
    {
        HMODULE self = nullptr;
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(&install),
                &self
            )) {
            ND_DEBUG("[probe] 模块已 PIN（禁用后仍需重启游戏才能彻底卸载）");
        }
    }
    gActive.store(true, std::memory_order_relaxed);
    gNrEnabled = config::nrActive(levelInWorld()) && nr::modelAvailable();
#ifdef TEST
    // Only the dump writer needs the mod directory; the NR model itself is
    // materialised next to the executable by utils::ensureApplicationModel.
    auto const      modDir = NeuroDragon::getInstance().getSelf().getModDir();
    std::error_code modDirError;
    auto const      modDirAbs  = std::filesystem::absolute(modDir, modDirError);
    std::wstring    modDirFull = (modDirError ? modDir : modDirAbs).wstring();
    nr::nrSetModDirectory(modDirFull.c_str());
#endif
    if (!config::get().nr.enabled) {
        neurodragon::log::write(0, "nr.info.disabled"_tr());
    } else if (!nr::modelAvailable()) {
        // config.json asks for NR but load() could not put the model next to the
        // executable. The load-time line says why; this one names the run's state so
        // the log never claims NR is disabled by configuration.
        neurodragon::log::write(1, "nr.info.unavailable"_tr());
    } else {
        neurodragon::log::write(0, "nr.info.enabled"_tr());
    }
    // Registered regardless of the startup value: NR can be enabled at runtime from
    // the panel, and its temporal history still has to be reset on a level change
    // (the VV path has no other level signal in the NR detour).
    registerLevelListeners();
    startWatcher();
    installSrFrameContextHook();
    return true;
}

void uninstall() {
    // Soft disable: the hooks stay installed (the module is pinned) and turn into
    // pass-throughs, which is the only version that cannot crash the client on
    // disable. A real unload needs a process restart.
    gActive.store(false, std::memory_order_relaxed);
    gWatcherStop.store(true, std::memory_order_relaxed);
    if (gWatcherThread.joinable()) {
        gWatcherThread.join();
    }
    nr::nrShutdown();
    sr::shutdown();
    auto& bus = ll::event::EventBus::getInstance();
    if (gJoinLevelListener) {
        bus.removeListener<ll::event::client::ClientJoinLevelEvent>(gJoinLevelListener);
        gJoinLevelListener.reset();
    }
    if (gExitLevelListener) {
        bus.removeListener<ll::event::client::ClientExitLevelEvent>(gExitLevelListener);
        gExitLevelListener.reset();
    }
}

bool isInstalled() { return gNgxHooked.load(std::memory_order_relaxed); }

std::uint64_t nrEvaluateSerial() { return gFrame.load(std::memory_order_relaxed); }

bool levelInWorld() { return gInWorld.load(std::memory_order_relaxed); }

#ifdef TEST
void requestNrToneDump() { gNrToneDumpRequested.store(true, std::memory_order_release); }
#endif

NrDiagnostic nrDiagnostic() {
    unsigned const state = gNrDiagState.load(std::memory_order_relaxed);
    return {
        gFrame.load(std::memory_order_relaxed),
        state & 0x1Fu,
        (state & 0x100u) != 0,
        (state & 0x200u) != 0,
        (state & 0x400u) != 0,
    };
}

} // namespace neurodragon::probe
