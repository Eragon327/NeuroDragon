#pragma once

#ifdef TEST
namespace neurodragon::fg::pair {
// Direct queue, after the producer submission. All inputs must be render-sized,
// shader-readable single-subresource textures. Directory must already exist.
// True means submitted AND signalled, not written. A full pair never blocks the GPU.
bool capture(void* queue, void* color, void* depth, void* rawMotion, void* taggedMotion, void* optionalPrepDepth,
             wchar_t const* directory, unsigned frame);
void poll(); // Called each flip; only maps slots whose fence has completed.
} // namespace neurodragon::fg::pair
#endif
