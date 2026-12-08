#pragma once

namespace neurodragon::fg::diagnostic {

enum class Mode : unsigned { Off, Copy, Zero, Negate, Horizontal, Vertical };

/// Session-only visual A/B. The initial mode is Off and every active mode expires
/// automatically after 30 seconds.
void setMode(Mode mode);
[[nodiscard]] Mode mode();

/// Records the visual A/B on `commandList` and returns the MV texture DLSS-G should
/// use. When the diagnostic is inactive or cannot run, this returns `motion` unchanged
/// so the render path keeps its existing motion-vector fallback.
[[nodiscard]] void* record(void* commandList, void* motion, unsigned width, unsigned height, unsigned slot);
void release();

}
