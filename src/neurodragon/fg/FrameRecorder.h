#pragma once

#ifdef TEST
#include <string>

// EXP-0240: TEST-only continuous recorder of the FG inputs. Armed from the panel, it
// copies every tagged real frame's prepared colour, depth and engine MV for a fixed
// duration, keeps a half-resolution copy in RAM, and writes the whole run to
// %TEMP%\NeuroDragon\FGRec\<dir>\ on a background thread when the time is up.
// While recording, the overlay draws the real-frame sequence as a barcode in the
// top-left corner so a frame of a screen video can be matched to the recorded data.
namespace neurodragon::fg::recorder {

void arm(unsigned seconds);
/// Cheap check before building a frame's metadata.
[[nodiscard]] bool wanted();
/// Flip thread, after a successful tag. `meta` is one JSON object (no newline).
void record(void* queue, void* color, void* depth, void* motion, unsigned sequence, std::string meta);
/// Flip thread, every frame: harvest finished copies, finish the run when due.
void poll();
/// Flip thread: the sequence the next overlay draw belongs to.
void noteSequence(unsigned sequence);
/// Overlay: true while the stamp should be drawn; `value` is the current sequence.
[[nodiscard]] bool stamp(unsigned* value);
/// Panel text: "", "recording 3.2/10 s 140 frames", "writing ...", "written <dir>".
[[nodiscard]] std::string status();
void release();

} // namespace neurodragon::fg::recorder
#endif
