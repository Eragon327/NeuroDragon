#pragma once

#include <string>

// The screenshot source: the engine's own finished frame, copied inside the engine's
// command stream instead of read off the swap chain at Present.
//
// Why (EXP-0312/0313): with DLSS-G on, one real frame presents several frames, and the
// Present hook runs for every one of them, so "read the back buffer at Present" can
// save an interpolated frame. Worse, the present/flip pipeline is concurrent enough
// that the first present after a $flip is not reliably the engine's frame (EXP-0314:
// the gated capture came out identical to the second present, a generated frame).
// A copy injected after the engine's own RT -> PRESENT list cannot race that: queue
// order puts it after the frame's work, so what it reads is the finished frame. EXP-0313
// verified it pixel-identical to the first present in 4/4 comparisons (FG off and 4x).
//
// The cost is one extra copy command per frame; the PNG readback happens only when the
// screenshot key asked for one, on the next $flip, so its synchronous map never lands
// in the middle of a frame.
namespace neurodragon::fg::finalshot {

/// The screenshot key: the next $flip publishes the most recent finished frame.
void requestScreenshot();

struct Shot {
    enum class Status {
        None,    ///< nothing was requested
        Waiting, ///< requested, but no completed copy yet (served on the next flip)
        Written, ///< file written, `path` is it
        Failed,  ///< a copy existed but did not reach a PNG
    };
    Status       status{Status::None};
    std::wstring path;
};

/// Called at the engine's $flip (ui::noteFlipBoundary): publishes the completed copy
/// when a screenshot was requested, drops it otherwise, so the next frame can record.
[[nodiscard]] Shot publishIfRequested(std::wstring const& directory);

/// Called from the overlay's ExecuteCommandLists detour once the submission has been
/// analysed. `split` is that submission's own pre-UI cut (0 = no display write in it).
/// Returns the insertion point (1-based: the engine list after the one that transitions
/// the display resource RENDER_TARGET -> PRESENT), 0 = no copy recorded.
unsigned prepare(void* queue, unsigned listCount, void* const* lists, unsigned split);
[[nodiscard]] void* list();
void submitted();
/// The recorded list was not submitted (another cut's list was missing): release it.
void drop();

/// resize / device loss: the recorded copy names resources of a graph that is gone.
void invalidate(char const* why);

/// Process going away: never release in-flight D3D12 objects here (same reason as
/// fg::hudless - freeing them during shutdown hung the exit before).
void uninstall();

} // namespace neurodragon::fg::finalshot
