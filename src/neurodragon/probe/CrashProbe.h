#pragma once

#include <cstdint>

// Diagnostic probe for the 2026-12-10 startup abort on the 4070 SUPER machine
// (EXP-0307, unknown U-fg-startup-fatal-invalidarg).
//
// What the dumps already established: the process died in the engine's own
// fatal-error report (std::terminate <- abort <- __fastfail(7)), the reporter's
// local HRESULT was 0x80070057 (E_INVALIDARG), and no thread was executing this
// mod at that moment. What they cannot say is *which* D3D12 call returned it and
// what the engine printed, because the engine formats that message with an
// internal printf-style function and hands it straight to a sink that terminates
// the process. Nothing of it reaches a log we can read.
//
// This probe covers that gap with three hooks, all of them release-safe and only
// meant for a build handed to one tester:
//
//  1. installEngineAssertHook - reproduce the engine's fatal text (level, format
//     expansion, caller module+RVA) before the sink runs. Every fatal report in
//     this build funnels through one function (256 call sites), so one hook sees
//     all of them, including the "Invalid Shader. FAILED 0x%08x" family.
//  2. installDeviceProbe - name the ID3D12Device Create* entry point that returns
//     a failing HRESULT, with a few descriptor fields and the caller's
//     module+RVA (so the address can be dropped straight into the IDB).
//  3. noteFlip - a first-flips heartbeat, so "died on the 3rd present" and "died
//     after 900 frames of loading screen" are distinguishable in the log.
//
// Nothing here changes engine behaviour: the assert hook forwards the text it
// captured (still fatal, still terminates), the Create* detours forward the
// call and the arguments unchanged.
//
// TEST builds only (2026-12-11, v0.3.0 release wrap-up). EXP-0307 was cancelled: the
// startup abort did not come back in 12 launches plus a soak, so a release DLL has no
// open question for this probe to answer, while it would put 13 detours on every
// player's per-frame Create* path. To diagnose a recurrence, build with
// `xmake f -p windows -a x64 -m release --test=y -y` and hand that DLL to the
// reporter; read the `[assert] level=`, `[d3d12] <entry> failed` and `[flip] n=`
// lines. In a release build every entry point below is an empty inline.
namespace neurodragon::probe::crash {

#ifdef TEST

/// Hook the engine's assert/fatal reporter (exe RVA 0xB720C10 for 1.26.51+0559ac5).
/// No-op (one log line) when the build's bytes do not match the fingerprint.
void installEngineAssertHook();

/// Hook the D3D12 create entry points on the game's device. Called once from the
/// first device the D3D12CreateDevice hook reports.
void installDeviceProbe(void* device);

/// First-flips heartbeat. `frame` is the 1-based flip count of this process.
void noteFlip(unsigned frame, void* swapChain);

#else

inline void installEngineAssertHook() {}
inline void installDeviceProbe(void*) {}
inline void noteFlip(unsigned, void*) {}

#endif

} // namespace neurodragon::probe::crash
