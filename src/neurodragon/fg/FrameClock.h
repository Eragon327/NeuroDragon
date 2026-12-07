#pragma once

#include <cstdint>
#include <vector>

namespace neurodragon::fg::clock {

/// Frame timing for the panel, measured at the engine's `$flip` (fg/Flip.cpp): one tick
/// per *rendered* frame. It replaces the overlay's per-native-Present timer, which with
/// DLSS-G ticked once per generated frame and drew a saw-tooth at 4x (2026-12-07).
///
/// Two rates, deliberately not derived from each other:
///   * rendered - flips per second, what the engine produces;
///   * output   - frames the runtime reports as presented (DLSS-G
///     `numFramesActuallyPresented`, summed per flip). 1 per flip while FG is off or
///     passing through, so on a menu it equals the rendered rate instead of claiming
///     "rendered x multiplier".
struct Stats {
    double        renderedFps{};
    double        renderedMs{};   ///< mean flip interval over the window
    double        outputFps{};
    bool          generating{};   ///< some flip in the window presented >= 2 frames
    std::uint64_t flips{};
};

/// Call once per flip, after the original flip returned. `presented` is the runtime's
/// frame count for this flip (0 or 1 = nothing generated).
void onFlip(unsigned presented);

[[nodiscard]] Stats stats();

/// Rendered frame times in ms, newest last, at most 240. Intervals over 250 ms (loading,
/// alt-tab, a breakpoint) are dropped rather than drawn as a spike that sets the scale.
[[nodiscard]] std::vector<float> history();

} // namespace neurodragon::fg::clock
