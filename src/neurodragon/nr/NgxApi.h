#pragma once

#include <Windows.h>

#include <d3d12.h>

namespace neurodragon::nr {

// NGX parameter access. This runtime is reached through measured vtable slots,
// never through the SDK header: the parameter object puts the resource overload
// at slot 1, unsigned at 3 and float at 6 (docs/D §4 pitfall 1), which is not
// the order the public header declares. Shared by every NR/SR translation unit.

constexpr int kSlotSetPtr = 1;  // void* / ID3D12Resource*
constexpr int kSlotSetU32 = 3;  // unsigned
constexpr int kSlotSetI32 = 4;  // int (the 310.x runtime reads its flags as int)
constexpr int kSlotSetF32 = 6;  // float
constexpr int kSlotGetU32 = 11; // unsigned read-back
constexpr int kSlotGetF32 = 14; // float read-back (probe scan: Sharpness = 0.35)

using SetPtrFn          = void (*)(void*, char const*, void*);
using SetU32Fn          = void (*)(void*, char const*, unsigned);
using SetI32Fn          = void (*)(void*, char const*, int);
using SetF32Fn          = void (*)(void*, char const*, float);
using GetU32Fn          = int (*)(void*, char const*, unsigned*);
using GetF32Fn          = int (*)(void*, char const*, float*);
using GetResFn          = int (*)(void*, char const*, void**);
using CreateFeatureFn   = int (*)(void*, int, void*, void**);
using EvaluateFeatureFn = int (*)(void*, void*, void const*, void*, void*);
using GetCapabilitiesFn = int (*)(void**);
using InitExtFn         = int (*)(unsigned long long, wchar_t const*, void*, int, void const*);
using InitFn            = int (*)(unsigned long long, wchar_t const*, void*, int);

// TRP's "custom engine" identity: the generic CMS id from NVIDIA's mapping table
// plus the newest feature API version the 310.x runtime understands.
constexpr unsigned long long kNrGenericCmsId      = 0x0876232Cull;
constexpr int                kNrFeatureApiVersion = 0x15;

struct RuntimeApi {
    char const*       name         = nullptr;
    HMODULE           module       = nullptr;
    CreateFeatureFn   create       = nullptr;
    EvaluateFeatureFn evaluate     = nullptr;
    GetCapabilitiesFn capabilities = nullptr;
};

using ReleaseFeatureFn = int (*)(void*);

// Only Init_with_ProjectID takes a FeatureCommonInfo; lay it out exactly as
// nvsdk_ngx_defs.h declares it (path list, internal data, logging info).
struct NgxPathList {
    wchar_t const* const* path;
    unsigned              length;
};

struct NgxLoggingInfo {
    void* callback;
    int   minimumLevel;
    bool  disableOtherSinks;
};

struct NgxFeatureCommonInfo {
    NgxPathList    pathList;
    void*          internalData;
    NgxLoggingInfo logging;
};

using InitProjectIdFn = int (*)(char const*, int, char const*, wchar_t const*, void*, NgxFeatureCommonInfo const*, int);

// Any project id works for a CUSTOM engine; the core maps it to the generic
// custom CMS id (0x0876232C) that the runtime's Init_Ext expects.
constexpr char const* kNrProjectId     = "f1b2e5d8-9c4a-4e7b-8a36-5d2e90c47a11";
constexpr char const* kNrEngineVersion = "0.1.0-neural-rendering-source";

template <class Fn>
Fn ngxSlot(void* object, int index) {
    auto** table = *reinterpret_cast<void***>(object);
    return reinterpret_cast<Fn>(table[index]);
}

void  paramSetPtr(void* params, char const* name, void* value);
void  paramSetU32(void* params, char const* name, unsigned value);
void  paramSetI32(void* params, char const* name, int value);
void  paramSetF32(void* params, char const* name, float value);
unsigned paramGetU32(void* params, char const* name);
float paramGetF32(void* params, char const* name);
void* paramGetResource(void* params, char const* name);

// One resource transition, plus the UAV barrier that a read-after-write needs:
// a transition barrier alone does not order UAV writes.
void transition(
    ID3D12GraphicsCommandList* cmd,
    ID3D12Resource*            resource,
    D3D12_RESOURCE_STATES      before,
    D3D12_RESOURCE_STATES      after
);

} // namespace neurodragon::nr
