#pragma once

namespace neurodragon::nr {

// One resolution change is one rebuild; the cap bounds a session that flips sizes
// constantly (a dynamic-resolution setting), so NR stays on the size it has instead
// of building features forever.
constexpr unsigned kMaxRebuilds = 64;
// Menu <-> world transitions can legitimately change the size twice in a row; a
// per-frame change is thrash, and rebuilding every frame of it would be worse.
constexpr unsigned kMinEvalsBetweenRebuilds = 20;

// ---- input scaling (docs/specs/nr.md §2.1) ---------------------------------
// Only the feature's work extent shrinks: the runtime's reconstruction contract
// expects Color/Output/Backbuffer subrects at the work extent and MVec/Depth
// subrects at the render extent, so the guides need no downscale pass.

int      inputPercentFromConfig();
unsigned scaledExtent(unsigned extent, int percent);
int      featurePercent(int placement);

// Feature extent for this frame/placement: the domain (what NR processes) times
// the percentage in effect. The guides are independent of this size.
void featureExtent(
    unsigned  domainWidth,
    unsigned  domainHeight,
    int       percent,
    unsigned& featureWidth,
    unsigned& featureHeight
);

} // namespace neurodragon::nr
