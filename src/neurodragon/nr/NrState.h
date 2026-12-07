#pragma once

#include <string>

namespace neurodragon::nr {

// Engine NGX identity, captured from the engine's own NVSDK_NGX_D3D12_Init* call
// (see probe/RenderProbe.cpp) and reused when we initialise the runtime ourselves.
extern unsigned long long gEngineAppId;
extern std::wstring       gEngineDataPath;

} // namespace neurodragon::nr
