#include "neurodragon/nr/NgxApi.h"

namespace neurodragon::nr {

void paramSetPtr(void* params, char const* name, void* value) {
    if (params && name) {
        ngxSlot<SetPtrFn>(params, kSlotSetPtr)(params, name, value);
    }
}

void paramSetU32(void* params, char const* name, unsigned value) {
    if (params && name) {
        ngxSlot<SetU32Fn>(params, kSlotSetU32)(params, name, value);
    }
}

void paramSetI32(void* params, char const* name, int value) {
    if (params && name) {
        ngxSlot<SetI32Fn>(params, kSlotSetI32)(params, name, value);
    }
}

void paramSetF32(void* params, char const* name, float value) {
    if (params && name) {
        ngxSlot<SetF32Fn>(params, kSlotSetF32)(params, name, value);
    }
}

unsigned paramGetU32(void* params, char const* name) {
    unsigned value = 0;
    if (params && name) {
        (void)ngxSlot<GetU32Fn>(params, kSlotGetU32)(params, name, &value);
    }
    return value;
}

float paramGetF32(void* params, char const* name) {
    float value = 0.0f;
    if (params && name) {
        (void)ngxSlot<GetF32Fn>(params, kSlotGetF32)(params, name, &value);
    }
    return value;
}

void* paramGetResource(void* params, char const* name) {
    // Measured read order for this runtime: 9 and 8 both return the D3D12
    // resource. Slot 14 used to be a "last resort" guess; it is the float getter
    // (docs/I §10), so reading it as a pointer would hand out 0.35 as an address.
    static constexpr int kSlots[] = {9, 8};
    for (int const index : kSlots) {
        void* value = nullptr;
        if (ngxSlot<GetResFn>(params, index)(params, name, &value) && value) {
            return value;
        }
    }
    return nullptr;
}

void transition(
    ID3D12GraphicsCommandList* cmd,
    ID3D12Resource*            resource,
    D3D12_RESOURCE_STATES      before,
    D3D12_RESOURCE_STATES      after
) {
    if (!resource || before == after) {
        return;
    }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource   = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter  = after;
    // Leaving a UAV state and reading the resource right away needs a UAV barrier;
    // a transition barrier alone does not order the UAV writes.
    if (before == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        D3D12_RESOURCE_BARRIER barriers[2]{};
        barriers[0].Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barriers[0].UAV.pResource = resource;
        barriers[1]               = barrier;
        cmd->ResourceBarrier(2, barriers);
        return;
    }
    cmd->ResourceBarrier(1, &barrier);
}

} // namespace neurodragon::nr
