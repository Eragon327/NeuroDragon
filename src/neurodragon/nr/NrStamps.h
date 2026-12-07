#pragma once

#include <Windows.h>

#include <d3d12.h>

#include <atomic>
#include <cstdint>

namespace neurodragon::nr {

// Bracket ids: 0 = whole NR evaluation, 1 = the engine's DLSS, 2 = encode,
// 3 = network evaluate, 4 = composite, 5 = RCAS sharpening.
constexpr int kStampKinds = 6;

// The panel reads these; the render thread publishes them a few times per second.
extern std::atomic<double>   gStampMedianMs[kStampKinds];
extern std::atomic<unsigned> gStampMedianCount[kStampKinds];

// Needed by the feature-creation path before the first stamp bracket exists.
bool ensureStamps(ID3D12Device* device);

// The panel's stamps-active readout; the ring type stays in the translation unit
// that owns the GPU queries.
bool stampsActive();

} // namespace neurodragon::nr
