#pragma once

#include <string>

namespace neurodragon::fg::probe {

/// Milliseconds since process creation (0 when the process times are unavailable).
/// Used by the F0 diagnostics to put factory/swap-chain creation, probe install and
/// the first flip on one timeline.
double msSinceProcessStart();

/// FG bootstrap: install the DXGI factory/device hooks, initialise Streamline on the
/// first *game* factory call, swap the factory/device for SL's proxies and wrap the
/// game's swap chain. This is a product path and runs in release too; only the F0
/// observations (creation timestamps, caller stacks, request descriptions) are
/// debug-level diagnostics that a release build compiles out.
///
/// `modDir` is only stored: Streamline's slInit runs on the first *game* factory
/// call, not here. Calling LoadLibrary/WinVerifyTrust from load() deadlocked the
/// client (EXP-0122/0123: 0-byte log, no window), which is the loader-lock shape.
void install(std::wstring const& modDir);
void installSwapChainHook(void* swapChain);
void uninstall();

} // namespace neurodragon::fg::probe
