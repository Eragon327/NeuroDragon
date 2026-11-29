#pragma once

// EXP-0241: the FG-only copy of the engine MV with implausible vectors removed.
//
// Written when the engine's actor vectors were wrong at the source (EXP-0244..0247: in a
// curve 82-97% of the cart's pixels pointed outside the previous frame, on ordinary frames
// the cart barely moved while its vectors carried it away). Per pixel: cam = the motion a
// static point at this depth would have; a vector farther than max(floor, |cam|) from cam
// became 0.
//
// EXP-0249/0250 fixed those vectors where the game hands them to the frame extractor
// (probe/PrevWorldProbe), and EXP-0251 turns this pass off by default: on the corrected
// recording it repairs 45 px and kills 161 correct ones. A moving actor is supposed to
// disagree with a camera-only reprojection, so zeroing it is now the error. Kept as an
// A/B switch (TEST panel); release uses the raw engine MV.
namespace neurodragon::fg::sanitize {

/// Records the pass on `commandList` and returns the texture DLSS-G should be tagged
/// with: the sanitised copy, or `motion` itself when the pass is off or cannot run.
/// `reprojection` is the row-major current-clip -> previous-clip matrix sent to DLSS-G
/// (row vectors, 16 floats). nullptr when this frame has none (the pass then only removes
/// non-finite vectors and vectors longer than half the render width).
[[nodiscard]] void* record(void* commandList, void* motion, void* depth, float const* reprojection, unsigned width,
                           unsigned height, unsigned slot);
void release();

/// Session-only A/B switch. Release builds also expose it (EXP-0254) because the only
/// in-game evidence about this rule is the user's eye at a cart turn; it is not persisted
/// and defaults to off.
void setEnabled(bool enabled);
[[nodiscard]] bool enabled();

} // namespace neurodragon::fg::sanitize
