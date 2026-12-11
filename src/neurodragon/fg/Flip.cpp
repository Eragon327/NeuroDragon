#include "neurodragon/fg/FrameClock.h"
#include "neurodragon/fg/FrameInputs.h"
#include "neurodragon/fg/Streamline.h"
#include "neurodragon/fg/SwapchainProbe.h"
#include "neurodragon/probe/CrashProbe.h"
#include "neurodragon/ui/Overlay.h"
#include "neurodragon/utils/Utils.h"

#include "ll/api/memory/Hook.h"
#include "mc/external/bgfx/RendererContextD3D12.h"

#include <atomic>

// The frame boundary. The target is the SDK's $flip thunk rather than DXGI Present:
// F1 hands the chain to Streamline's proxy, so the Present the overlay sees is *inside*
// SL's own present path - by the time it runs, SL has already accounted for the frame,
// and a tag submitted there describes a frame SL has decided about. $flip runs once per
// frame, before SL touches the Present, which is the boundary the DLSS-G contract wants
// for slSetConstants/slSetTagForFrame (EXP-0150 review). This hook is unconditional: the
// inputs exist in release too, only the F0 diagnosis around it is TEST-only.
LL_AUTO_TYPE_INSTANCE_HOOK(
    RendererContextFlipHook,
    ll::memory::HookPriority::Normal,
    bgfx::d3d12::RendererContextD3D12,
    &bgfx::d3d12::RendererContextD3D12::$flip,
    void
) {
    static std::atomic_bool logged{};
    // EXP-0307: a first-flips heartbeat. The 2026-12-10 crashes all happened in the
    // window where this hook already ran and the overlay was not installed yet, and
    // the log could not say whether that was flip 1 or flip 900.
    static std::atomic<unsigned> flips{};
    ::neurodragon::probe::crash::noteFlip(flips.fetch_add(1, std::memory_order_relaxed) + 1, this->m_swapChain);
    if (!logged.exchange(true, std::memory_order_relaxed)) {
        ND_DEBUG(
            "[fg] first flip t={:.1f}ms context={:p} swapChain={:p}",
            ::neurodragon::fg::probe::msSinceProcessStart(),
            static_cast<void*>(this),
            static_cast<void*>(this->m_swapChain)
        );
    }
    // The Streamline bootstrap + F0 factory/chain probe: the hooks are a product path
    // (release installs them too); only the diagnostics around them are TEST-only.
    ::neurodragon::fg::probe::installSwapChainHook(this->m_swapChain);
    // The screenshot path: the flip is the frame boundary, and the previous frame's
    // engine-side copy is complete by now (fg/FinalShot.h).
    ::neurodragon::ui::noteFlipBoundary();

    // F2: constants + Depth/MV tags, once per frame, before the original flip (and thus
    // before Streamline's proxy Present).
    ::neurodragon::fg::inputs::presentFrame(this->m_swapChain);
    // EXP-0190: DLSS-G finds the frame's common constants through these two markers;
    // they must carry the same token and sit around the actual present.
    ::neurodragon::fg::inputs::presentMarker(true);
    origin();
    ::neurodragon::fg::inputs::presentMarker(false);
    // EXP-0192: same order as the working reference integration - the present has
    // returned, so Reflex can pace the next frame.
    ::neurodragon::fg::inputs::reflexSleep();
    // Panel timing: one tick per rendered frame, with the runtime's own count of frames
    // it presented for it (1 unless DLSS-G is on and generating).
    ::neurodragon::fg::clock::onFlip(
        ::neurodragon::fg::streamline::dlssgOn() ? ::neurodragon::fg::streamline::dlssgStatus().presented : 1u
    );
    ::neurodragon::fg::streamline::logDeviceRemovedReason("flip");
}
