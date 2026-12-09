#pragma once

#include "neurodragon/utils/GpuName.h"

#include <string>
#include <vector>

namespace neurodragon::utils {

// One NVIDIA display adapter as the display stack enumerates it. The model policy
// (nr/NrModel.cpp) needs two facts: which card, and which RTX generation it belongs
// to; the PCI id is kept so a report from another machine can be judged without the
// machine at hand.
struct GpuAdapter {
    std::string description; // "NVIDIA GeForce RTX 3070", UTF-8
    int         series = 0;  // 0 unknown, 10 = older than RTX 20, else 20/30/40/50
    std::string deviceId;    // PCI\VEN_10DE&DEV_2484&SUBSYS_...
};

// Every NVIDIA display adapter, best candidate first (higher RTX series wins).
//
// EnumDisplayDevices, not DXGI and not the display class registry on purpose: this
// runs from load(), where loading a module deadlocked the client once
// (EXP-0122/0123), and advapi32 is not guaranteed to be loaded yet. user32 always
// is. The enumeration lists every adapter in the system, including the discrete GPU
// of a hybrid laptop while the iGPU drives the panel - verified 2026-12-09 on an
// RTX 5070 Laptop + Intel Graphics machine, which returned both.
//
// The authoritative answer for the card that actually renders comes later, from the
// device's own adapter (nr::modelNoteRenderAdapter).
std::vector<GpuAdapter> nvidiaAdapters();

} // namespace neurodragon::utils
