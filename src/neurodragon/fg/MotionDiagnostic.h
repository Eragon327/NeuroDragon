#pragma once

#ifdef TEST
namespace neurodragon::fg::diagnostic {

enum class Mode : unsigned { Off, Copy, Zero, Negate, Horizontal, Vertical };

void setMode(Mode mode);
[[nodiscard]] Mode mode();
[[nodiscard]] void* record(void* commandList, void* motion, unsigned width, unsigned height, unsigned slot);
void release();

}
#endif
