#pragma once

#include <Windows.h>

#include <string>

namespace neurodragon::nr {

// The 310.x NR runtime refuses to initialise or create a feature unless the
// module that called into it reports a path containing "nvngx.dll":
// NVSDK_NGX_D3D12_Init_Ext (rva 0x15df0 of the 310.8 build) and CreateFeature
// (rva 0x15750) call GetModuleHandleExA(FROM_ADDRESS, _ReturnAddress()) +
// GetModuleFileNameW and return 0xBAD00002 otherwise (measured 2026-12-09).
//
// In Bedrock the caller is the engine or this mod, never an NGX module, so the
// runtime is unusable as-is - which is exactly why the runtime-fallback ladder
// in NrFeature.cpp only ever saw 0xBAD00002. This rewrites the runtime's own
// GetModuleFileNameW/A imports so that a query for any module *except the
// runtime itself* answers with the NGX core's path. The runtime's self-queries
// stay truthful, same as TheosRP's NeuralRenderingModulePathHook; the
// standalone demo (_local/tools/nreval) carries the same logic and reproduces
// the 0xBAD00002 failure with the hook switched off.
//
// Install it before the first call into the runtime's Init/Init_Ext/
// CreateFeature and restore it when the feature retires.

// Idempotent for the same (module, path) pair; a different pair restores the
// previous one first. Returns the number of import slots rewritten, 0 when the
// module had no matching import.
unsigned installModulePathHook(HMODULE featureModule, std::wstring const& normalLoaderPath);

// Puts the original import pointers back. Safe when nothing is installed.
void restoreModulePathHook();

// Slots currently patched / paths rewritten since the first install (diagnostics).
unsigned modulePathHookSlots();
unsigned modulePathHookRewrites();

} // namespace neurodragon::nr
