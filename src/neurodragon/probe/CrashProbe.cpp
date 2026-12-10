#include "neurodragon/probe/CrashProbe.h"

// TEST builds only: release gets the empty inlines from CrashProbe.h (see there).
#ifdef TEST

#include <Windows.h>
#include <d3d12.h>

#include "neurodragon/Macro.h"

#include "ll/api/memory/Hook.h"

#include "neurodragon/utils/Utils.h"

#include <MinHook.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include <string>

// Include order above is the one docs/D §4 pitfall 5 requires: <d3d12.h> first,
// then Macro.h (the mc/_HeaderOutputPredefine shell shim), then anything that
// reaches mc/ (every ll/api header does, through ll/api/Expected.h).
namespace neurodragon::probe::crash {
namespace {

// ---------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------

/// "Minecraft.Windows.exe+0xDF992F0"-style tag. The RVA is what an IDB session
/// wants: the same numbers that produced this analysis are quoted in the ledger,
/// so a log line can be dropped straight into IDA without arithmetic.
std::string callerTag(void* address) {
    if (!address) {
        return "?";
    }
    HMODULE module{};
    if (!::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(address),
            &module
        )
        || !module) {
        return "?";
    }
    wchar_t path[MAX_PATH]{};
    ::GetModuleFileNameW(module, path, MAX_PATH);
    wchar_t const* name = path;
    for (wchar_t const* p = path; *p; ++p) {
        if (*p == L'\\' || *p == L'/') {
            name = p + 1;
        }
    }
    char rva[32]{};
    std::snprintf(
        rva,
        sizeof rva,
        "+0x%llX",
        static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(address) - reinterpret_cast<std::uintptr_t>(module))
    );
    return utils::toUtf8(name) + rva;
}

// ---------------------------------------------------------------------------
// 1. The engine's fatal reporter
// ---------------------------------------------------------------------------
//
// Every renderer assert and every fatal report in this build goes through one
// printf-style function (256 call sites, found by scanning for `call` targets in
// the dumps' analysis): it expands the message into an 8 KiB stack buffer and
// hands it to a sink through [[qword_151F2C938]+8]. The sink terminates the
// process for every level except 4, which is why a failed resource creation shows
// up as 0xC0000409 / fastfail(7) instead of a D3D12 error.
//
// The message itself never reaches a log: the sink is the last consumer. Capturing
// it here is the whole point of the probe - it names the failure ("Failed to
// create resource. FAILED 0x80070057") that the dumps could only narrow down to
// "some create returned E_INVALIDARG".
//
// Signature comes from `scripts/agentflow/re_kb.py sig --rva 0xb720c10`
// (unique at 16 bytes on 1.26.51+0559ac5). A mismatch means this is not the build
// the probe was written for: skip the hook and say so, never guess at an address
// inside a hot engine path.
constexpr std::uintptr_t kEngineReporterRva = 0xB720C10;
constexpr unsigned char  kEngineReporterSig[16] = {
    0x55, 0x56, 0x57, 0x53, 0xB8, 0x18, 0x20, 0x00, 0x00, 0xE8, 0xD2, 0xF2, 0x9A, 0x02, 0x48, 0x29
};

using EngineReporterFn = std::int64_t (*)(unsigned int level, char const* format, ...);

EngineReporterFn gEngineReporter{};
std::atomic<int> gReporterLogged{};

std::int64_t engineReporterDetour(unsigned int level, char const* format, ...) {
    char text[1536]{};
    va_list args;
    va_start(args, format);
    if (format) {
        ::vsnprintf(text, sizeof text - 1, format, args);
    }
    va_end(args);

    // Level 4 is the only one whose sink returns. Everything else ends the process
    // inside the call below, so this line is the last thing the log gets and it has
    // to carry everything: level, caller and the fully expanded text.
    if (gReporterLogged.fetch_add(1, std::memory_order_relaxed) < 64) {
        utils::logger().warn(
            "[assert] level={} fatal={} caller={} text=\"{}\"",
            level,
            level == 4 ? 0 : 1,
            callerTag(_ReturnAddress()),
            text
        );
    }

    // Forward the expanded text, not the original arguments: a variadic detour
    // cannot replay its va_list into `...`. The callee re-formats "%s" and the
    // sink sees the same message it would have produced itself.
    return gEngineReporter(level, "%s", text);
}

// ---------------------------------------------------------------------------
// 2. ID3D12Device create entry points
// ---------------------------------------------------------------------------
//
// Slot numbers are ID3D12Device's, which every later device interface keeps as a
// prefix: 10 CreateGraphicsPipelineState, 11 CreateComputePipelineState,
// 16 CreateRootSignature, 27 CreateCommittedResource, 29 CreatePlacedResource.
// ID3D12Device2::CreatePipelineState is 47 (44..46 are Device1's three methods) -
// hooking 46 by mistake would redefine SetResidencyPriority.
constexpr std::size_t kSlotCreateGraphicsPso  = 10;
constexpr std::size_t kSlotCreateComputePso   = 11;
constexpr std::size_t kSlotCreateRootSignature = 16;
constexpr std::size_t kSlotCreateCommitted     = 27;
constexpr std::size_t kSlotCreatePlaced        = 29;
constexpr std::size_t kSlotCreatePsoStream     = 47;

// The startup path also creates queues, allocators, command lists, heaps and fences
// before it ever creates a resource, and a failure there would report through the
// same fatal sink with the same "FAILED 0x%08x" text. One remote round is expensive,
// so the cheap entry points are covered too:
//  8 CreateCommandQueue, 9 CreateCommandAllocator, 12 CreateCommandList,
// 14 CreateDescriptorHeap, 28 CreateHeap, 30 CreateReservedResource, 36 CreateFence.
constexpr std::size_t kSlotCreateCommandQueue    = 8;
constexpr std::size_t kSlotCreateCommandAlloc   = 9;
constexpr std::size_t kSlotCreateCommandList    = 12;
constexpr std::size_t kSlotCreateDescriptorHeap = 14;
constexpr std::size_t kSlotCreateHeap           = 28;
constexpr std::size_t kSlotCreateReserved       = 30;
constexpr std::size_t kSlotCreateFence          = 36;

using CreateGraphicsPsoFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, D3D12_GRAPHICS_PIPELINE_STATE_DESC const*, REFIID, void**);
using CreateComputePsoFn  = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, D3D12_COMPUTE_PIPELINE_STATE_DESC const*, REFIID, void**);
using CreateRootSigFn     = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, void const*, SIZE_T, REFIID, void**);
using CreateCommittedFn   = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device*,
    D3D12_HEAP_PROPERTIES const*,
    D3D12_HEAP_FLAGS,
    D3D12_RESOURCE_DESC const*,
    D3D12_RESOURCE_STATES,
    D3D12_CLEAR_VALUE const*,
    REFIID,
    void**
);
using CreatePlacedFn      = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device*,
    ID3D12Heap*,
    UINT64,
    D3D12_RESOURCE_DESC const*,
    D3D12_RESOURCE_STATES,
    D3D12_CLEAR_VALUE const*,
    REFIID,
    void**
);
// d3d12.h's D3D12_PIPELINE_STATE_STREAM_DESC is {SIZE_T SizeInBytes; void* pPipelineStateSubobjectStream};
// spelled here so the probe does not depend on which SDK revision defined it.
struct PsoStreamDesc {
    SIZE_T sizeInBytes;
    void*  subobjectStream;
};
using CreatePsoStreamFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device2*, PsoStreamDesc const*, REFIID, void**);
using CreateCommandQueueFn    = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, D3D12_COMMAND_QUEUE_DESC const*, REFIID, void**);
using CreateCommandAllocFn    = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
using CreateCommandListFn     = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device*,
    UINT,
    D3D12_COMMAND_LIST_TYPE,
    ID3D12CommandAllocator*,
    ID3D12PipelineState*,
    REFIID,
    void**
);
using CreateDescriptorHeapFn  = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, D3D12_DESCRIPTOR_HEAP_DESC const*, REFIID, void**);
using CreateHeapFn            = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, D3D12_HEAP_DESC const*, REFIID, void**);
using CreateReservedFn        = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device*,
    D3D12_RESOURCE_DESC const*,
    D3D12_RESOURCE_STATES,
    D3D12_CLEAR_VALUE const*,
    REFIID,
    void**
);
using CreateFenceFn           = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);

CreateGraphicsPsoFn gCreateGraphicsPso{};
CreateComputePsoFn  gCreateComputePso{};
CreateRootSigFn     gCreateRootSig{};
CreateCommittedFn   gCreateCommitted{};
CreatePlacedFn      gCreatePlaced{};
CreatePsoStreamFn   gCreatePsoStream{};
CreateCommandQueueFn   gCreateCommandQueue{};
CreateCommandAllocFn   gCreateCommandAlloc{};
CreateCommandListFn    gCreateCommandList{};
CreateDescriptorHeapFn gCreateDescriptorHeap{};
CreateHeapFn           gCreateHeap{};
CreateReservedFn       gCreateReserved{};
CreateFenceFn          gCreateFence{};

std::atomic<int> gCreateLogged{};   // cap: a failing frame loop must not flood the log
std::atomic<int> gCreateOkLogged{}; // one "the hook is live" line per entry point

std::string describeResource(D3D12_RESOURCE_DESC const* desc) {
    if (!desc) {
        return "desc=null";
    }
    char out[256]{};
    std::snprintf(
        out,
        sizeof out,
        "dim=%u fmt=%u %llux%u mips=%u samples=%u flags=0x%X",
        static_cast<unsigned>(desc->Dimension),
        static_cast<unsigned>(desc->Format),
        static_cast<unsigned long long>(desc->Width),
        static_cast<unsigned>(desc->Height),
        static_cast<unsigned>(desc->MipLevels),
        static_cast<unsigned>(desc->SampleDesc.Count),
        static_cast<unsigned>(desc->Flags)
    );
    return out;
}

void noteResult(char const* what, HRESULT hr, void* caller, std::string const& detail) {
    if (FAILED(hr)) {
        if (gCreateLogged.fetch_add(1, std::memory_order_relaxed) < 64) {
            utils::logger().warn(
                "[d3d12] {} failed hr=0x{:08X} caller={} {}",
                what,
                static_cast<unsigned>(hr),
                callerTag(caller),
                detail
            );
        }
        return;
    }
    if (gCreateOkLogged.fetch_add(1, std::memory_order_relaxed) < 1) {
        utils::logger().info("[d3d12] {} ok caller={} {}", what, callerTag(caller), detail);
    }
}

HRESULT STDMETHODCALLTYPE createGraphicsPsoDetour(
    ID3D12Device*                      self,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC const* desc,
    REFIID                             riid,
    void**                             out
) {
    HRESULT hr = gCreateGraphicsPso(self, desc, riid, out);
    if (desc) {
        char detail[192]{};
        std::snprintf(
            detail,
            sizeof detail,
            "vs=%p ps=%p rtvFmt=%u dsvFmt=%u samples=%u",
            desc->VS.pShaderBytecode,
            desc->PS.pShaderBytecode,
            static_cast<unsigned>(desc->RTVFormats[0]),
            static_cast<unsigned>(desc->DSVFormat),
            static_cast<unsigned>(desc->SampleDesc.Count)
        );
        noteResult("CreateGraphicsPipelineState", hr, _ReturnAddress(), detail);
    } else {
        noteResult("CreateGraphicsPipelineState", hr, _ReturnAddress(), "desc=null");
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE createComputePsoDetour(
    ID3D12Device*                     self,
    D3D12_COMPUTE_PIPELINE_STATE_DESC const* desc,
    REFIID                            riid,
    void**                            out
) {
    HRESULT hr = gCreateComputePso(self, desc, riid, out);
    char    detail[160]{};
    std::snprintf(
        detail,
        sizeof detail,
        "cs=%p flags=0x%X nodes=%u",
        desc ? desc->CS.pShaderBytecode : nullptr,
        desc ? static_cast<unsigned>(desc->Flags) : 0u,
        desc ? desc->NodeMask : 0u
    );
    noteResult("CreateComputePipelineState", hr, _ReturnAddress(), detail);
    return hr;
}

HRESULT STDMETHODCALLTYPE createRootSignatureDetour(
    ID3D12Device* self,
    UINT          nodeMask,
    void const*   blob,
    SIZE_T        blobSize,
    REFIID        riid,
    void**        out
) {
    HRESULT hr = gCreateRootSig(self, nodeMask, blob, blobSize, riid, out);
    char    detail[128]{};
    // The blob header carries the root-signature version; a mismatched version is
    // one of the ways D3D12 answers E_INVALIDARG here.
    unsigned version = 0;
    if (blob && blobSize >= 8) {
        std::memcpy(&version, blob, sizeof version);
    }
    std::snprintf(
        detail,
        sizeof detail,
        "bytes=%llu blobVersion=%u nodeMask=%u",
        static_cast<unsigned long long>(blobSize),
        version,
        nodeMask
    );
    noteResult("CreateRootSignature", hr, _ReturnAddress(), detail);
    return hr;
}

HRESULT STDMETHODCALLTYPE createCommittedDetour(
    ID3D12Device*              self,
    D3D12_HEAP_PROPERTIES const* heapProperties,
    D3D12_HEAP_FLAGS           heapFlags,
    D3D12_RESOURCE_DESC const* desc,
    D3D12_RESOURCE_STATES      initialState,
    D3D12_CLEAR_VALUE const*   optimizedClearValue,
    REFIID                     riid,
    void**                     out
) {
    HRESULT hr = gCreateCommitted(self, heapProperties, heapFlags, desc, initialState, optimizedClearValue, riid, out);
    std::string detail = describeResource(desc);
    char        tail[128]{};
    std::snprintf(
        tail,
        sizeof tail,
        " heapType=%u heapFlags=0x%X state=%u",
        heapProperties ? static_cast<unsigned>(heapProperties->Type) : 0u,
        static_cast<unsigned>(heapFlags),
        static_cast<unsigned>(initialState)
    );
    noteResult("CreateCommittedResource", hr, _ReturnAddress(), detail + tail);
    return hr;
}

HRESULT STDMETHODCALLTYPE createPlacedDetour(
    ID3D12Device*              self,
    ID3D12Heap*                heap,
    UINT64                     heapOffset,
    D3D12_RESOURCE_DESC const* desc,
    D3D12_RESOURCE_STATES      initialState,
    D3D12_CLEAR_VALUE const*   optimizedClearValue,
    REFIID                     riid,
    void**                     out
) {
    HRESULT hr = gCreatePlaced(self, heap, heapOffset, desc, initialState, optimizedClearValue, riid, out);
    std::string detail = describeResource(desc);
    char        tail[96]{};
    std::snprintf(
        tail,
        sizeof tail,
        " heap=%p offset=%llu state=%u",
        static_cast<void*>(heap),
        static_cast<unsigned long long>(heapOffset),
        static_cast<unsigned>(initialState)
    );
    noteResult("CreatePlacedResource", hr, _ReturnAddress(), detail + tail);
    return hr;
}

HRESULT STDMETHODCALLTYPE createPsoStreamDetour(
    ID3D12Device2*         self,
    PsoStreamDesc const*   desc,
    REFIID                 riid,
    void**                 out
) {
    HRESULT hr = gCreatePsoStream(self, desc, riid, out);
    char    detail[96]{};
    std::snprintf(
        detail,
        sizeof detail,
        "bytes=%llu",
        desc ? static_cast<unsigned long long>(desc->sizeInBytes) : 0ULL
    );
    noteResult("CreatePipelineState", hr, _ReturnAddress(), detail);
    return hr;
}

HRESULT STDMETHODCALLTYPE createCommandQueueDetour(
    ID3D12Device*                self,
    D3D12_COMMAND_QUEUE_DESC const* desc,
    REFIID                       riid,
    void**                       out
) {
    HRESULT hr = gCreateCommandQueue(self, desc, riid, out);
    char    detail[128]{};
    std::snprintf(
        detail,
        sizeof detail,
        "type=%u priority=%d flags=0x%X node=%u",
        desc ? static_cast<unsigned>(desc->Type) : 0u,
        desc ? desc->Priority : 0,
        desc ? static_cast<unsigned>(desc->Flags) : 0u,
        desc ? desc->NodeMask : 0u
    );
    noteResult("CreateCommandQueue", hr, _ReturnAddress(), detail);
    return hr;
}

HRESULT STDMETHODCALLTYPE createCommandAllocDetour(
    ID3D12Device*           self,
    D3D12_COMMAND_LIST_TYPE type,
    REFIID                  riid,
    void**                  out
) {
    HRESULT hr = gCreateCommandAlloc(self, type, riid, out);
    char    detail[64]{};
    std::snprintf(detail, sizeof detail, "type=%u", static_cast<unsigned>(type));
    noteResult("CreateCommandAllocator", hr, _ReturnAddress(), detail);
    return hr;
}

HRESULT STDMETHODCALLTYPE createCommandListDetour(
    ID3D12Device*           self,
    UINT                    nodeMask,
    D3D12_COMMAND_LIST_TYPE type,
    ID3D12CommandAllocator* allocator,
    ID3D12PipelineState*    initialState,
    REFIID                  riid,
    void**                  out
) {
    HRESULT hr = gCreateCommandList(self, nodeMask, type, allocator, initialState, riid, out);
    char    detail[128]{};
    std::snprintf(
        detail,
        sizeof detail,
        "type=%u allocator=%p pso=%p node=%u",
        static_cast<unsigned>(type),
        static_cast<void*>(allocator),
        static_cast<void*>(initialState),
        nodeMask
    );
    noteResult("CreateCommandList", hr, _ReturnAddress(), detail);
    return hr;
}

HRESULT STDMETHODCALLTYPE createDescriptorHeapDetour(
    ID3D12Device*                  self,
    D3D12_DESCRIPTOR_HEAP_DESC const* desc,
    REFIID                         riid,
    void**                         out
) {
    HRESULT hr = gCreateDescriptorHeap(self, desc, riid, out);
    char    detail[128]{};
    std::snprintf(
        detail,
        sizeof detail,
        "type=%u count=%u flags=0x%X node=%u",
        desc ? static_cast<unsigned>(desc->Type) : 0u,
        desc ? desc->NumDescriptors : 0u,
        desc ? static_cast<unsigned>(desc->Flags) : 0u,
        desc ? desc->NodeMask : 0u
    );
    noteResult("CreateDescriptorHeap", hr, _ReturnAddress(), detail);
    return hr;
}

HRESULT STDMETHODCALLTYPE createHeapDetour(
    ID3D12Device*            self,
    D3D12_HEAP_DESC const*   desc,
    REFIID                   riid,
    void**                   out
) {
    HRESULT hr = gCreateHeap(self, desc, riid, out);
    char    detail[160]{};
    std::snprintf(
        detail,
        sizeof detail,
        "bytes=%llu heapType=%u alignment=%llu flags=0x%X",
        desc ? static_cast<unsigned long long>(desc->SizeInBytes) : 0ULL,
        desc ? static_cast<unsigned>(desc->Properties.Type) : 0u,
        desc ? static_cast<unsigned long long>(desc->Alignment) : 0ULL,
        desc ? static_cast<unsigned>(desc->Flags) : 0u
    );
    noteResult("CreateHeap", hr, _ReturnAddress(), detail);
    return hr;
}

HRESULT STDMETHODCALLTYPE createReservedDetour(
    ID3D12Device*              self,
    D3D12_RESOURCE_DESC const* desc,
    D3D12_RESOURCE_STATES      initialState,
    D3D12_CLEAR_VALUE const*   optimizedClearValue,
    REFIID                     riid,
    void**                     out
) {
    HRESULT     hr     = gCreateReserved(self, desc, initialState, optimizedClearValue, riid, out);
    std::string detail = describeResource(desc);
    noteResult("CreateReservedResource", hr, _ReturnAddress(), detail);
    return hr;
}

HRESULT STDMETHODCALLTYPE createFenceDetour(
    ID3D12Device*     self,
    UINT64            initialValue,
    D3D12_FENCE_FLAGS flags,
    REFIID            riid,
    void**            out
) {
    HRESULT hr = gCreateFence(self, initialValue, flags, riid, out);
    char    detail[96]{};
    std::snprintf(detail, sizeof detail, "initial=%llu flags=0x%X", static_cast<unsigned long long>(initialValue), static_cast<unsigned>(flags));
    noteResult("CreateFence", hr, _ReturnAddress(), detail);
    return hr;
}

bool hookSlot(char const* name, void* target, void* detour, void** original) {    if (!target) {
        return false;
    }
    MH_STATUS status = ::MH_CreateHook(target, detour, original);
    if (status != MH_OK) {
        utils::logger().warn("[d3d12] hook {} failed create status={}", name, static_cast<int>(status));
        return false;
    }
    status = ::MH_EnableHook(target);
    if (status != MH_OK) {
        ::MH_RemoveHook(target);
        utils::logger().warn("[d3d12] hook {} failed enable status={}", name, static_cast<int>(status));
        return false;
    }
    return true;
}

} // namespace

void installEngineAssertHook() {
    static std::atomic_bool installed{};
    if (installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    HMODULE exe = ::GetModuleHandleW(L"Minecraft.Windows.exe");
    if (!exe) {
        utils::logger().warn("[assert] probe skipped: Minecraft.Windows.exe not found");
        return;
    }
    auto* target = reinterpret_cast<unsigned char*>(exe) + kEngineReporterRva;
    if (std::memcmp(target, kEngineReporterSig, sizeof kEngineReporterSig) != 0) {
        // A different build: the RVA means something else there. Say which byte
        // tripped so a later run can tell "wrong build" from "probe off".
        utils::logger().warn(
            "[assert] probe skipped: signature mismatch at exe+0x{:X} (first byte 0x{:02X})",
            kEngineReporterRva,
            static_cast<unsigned>(target[0])
        );
        return;
    }

    int const rc = ll::memory::hook(
        target,
        reinterpret_cast<void*>(&engineReporterDetour),
        reinterpret_cast<void**>(&gEngineReporter),
        ll::memory::HookPriority::Normal,
        false /* suspendThreads */
    );
    if (rc != 0 || !gEngineReporter) {
        utils::logger().warn("[assert] probe hook failed rc={}", rc);
        return;
    }
    utils::logger().info("[assert] probe armed at exe+0x{:X}", kEngineReporterRva);
}

void installDeviceProbe(void* device) {
    static std::atomic_bool installed{};
    if (!device || installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    auto* d3dDevice = static_cast<ID3D12Device*>(device);

    MH_STATUS init = ::MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
        utils::logger().warn("[d3d12] create probe skipped: MinHook init {}", static_cast<int>(init));
        return;
    }

    void** vtbl = *reinterpret_cast<void***>(d3dDevice);
    if (!vtbl) {
        utils::logger().warn("[d3d12] create probe skipped: device 0x{:x} has no vtable", reinterpret_cast<std::uintptr_t>(device));
        return;
    }

    bool any = hookSlot(
        "CreateGraphicsPipelineState",
        vtbl[kSlotCreateGraphicsPso],
        reinterpret_cast<void*>(&createGraphicsPsoDetour),
        reinterpret_cast<void**>(&gCreateGraphicsPso)
    );
    any |= hookSlot(
        "CreateComputePipelineState",
        vtbl[kSlotCreateComputePso],
        reinterpret_cast<void*>(&createComputePsoDetour),
        reinterpret_cast<void**>(&gCreateComputePso)
    );
    any |= hookSlot(
        "CreateRootSignature",
        vtbl[kSlotCreateRootSignature],
        reinterpret_cast<void*>(&createRootSignatureDetour),
        reinterpret_cast<void**>(&gCreateRootSig)
    );
    any |= hookSlot(
        "CreateCommittedResource",
        vtbl[kSlotCreateCommitted],
        reinterpret_cast<void*>(&createCommittedDetour),
        reinterpret_cast<void**>(&gCreateCommitted)
    );
    any |= hookSlot(
        "CreatePlacedResource",
        vtbl[kSlotCreatePlaced],
        reinterpret_cast<void*>(&createPlacedDetour),
        reinterpret_cast<void**>(&gCreatePlaced)
    );
    any |= hookSlot(
        "CreateCommandQueue",
        vtbl[kSlotCreateCommandQueue],
        reinterpret_cast<void*>(&createCommandQueueDetour),
        reinterpret_cast<void**>(&gCreateCommandQueue)
    );
    any |= hookSlot(
        "CreateCommandAllocator",
        vtbl[kSlotCreateCommandAlloc],
        reinterpret_cast<void*>(&createCommandAllocDetour),
        reinterpret_cast<void**>(&gCreateCommandAlloc)
    );
    any |= hookSlot(
        "CreateCommandList",
        vtbl[kSlotCreateCommandList],
        reinterpret_cast<void*>(&createCommandListDetour),
        reinterpret_cast<void**>(&gCreateCommandList)
    );
    any |= hookSlot(
        "CreateDescriptorHeap",
        vtbl[kSlotCreateDescriptorHeap],
        reinterpret_cast<void*>(&createDescriptorHeapDetour),
        reinterpret_cast<void**>(&gCreateDescriptorHeap)
    );
    any |= hookSlot(
        "CreateHeap",
        vtbl[kSlotCreateHeap],
        reinterpret_cast<void*>(&createHeapDetour),
        reinterpret_cast<void**>(&gCreateHeap)
    );
    any |= hookSlot(
        "CreateReservedResource",
        vtbl[kSlotCreateReserved],
        reinterpret_cast<void*>(&createReservedDetour),
        reinterpret_cast<void**>(&gCreateReserved)
    );
    any |= hookSlot(
        "CreateFence",
        vtbl[kSlotCreateFence],
        reinterpret_cast<void*>(&createFenceDetour),
        reinterpret_cast<void**>(&gCreateFence)
    );

    // Slot 47 only exists on ID3D12Device2 and later; ask before touching it so an
    // older device cannot send SetResidencyPriority into a create signature.
    ID3D12Device2* device2{};
    if (SUCCEEDED(d3dDevice->QueryInterface(IID_PPV_ARGS(&device2))) && device2) {
        any |= hookSlot(
            "CreatePipelineState",
            vtbl[kSlotCreatePsoStream],
            reinterpret_cast<void*>(&createPsoStreamDetour),
            reinterpret_cast<void**>(&gCreatePsoStream)
        );
        device2->Release();
    }

    if (!any) {
        utils::logger().warn("[d3d12] create probe: no entry point hooked");
        return;
    }
    utils::logger().info(
        "[d3d12] create probe armed on device 0x{:x}",
        reinterpret_cast<std::uintptr_t>(device)
    );
}

void noteFlip(unsigned frame, void* swapChain) {
    // 1..40 catch a death inside the first presents (the 2026-12-10 crashes all
    // happened there); every 300th afterwards keeps a long session's timeline
    // readable without a line per frame.
    if (frame > 40 && (frame % 300) != 0) {
        return;
    }
    utils::logger().info("[flip] n={} chain=0x{:x}", frame, reinterpret_cast<std::uintptr_t>(swapChain));
}

} // namespace neurodragon::probe::crash

#endif // TEST
