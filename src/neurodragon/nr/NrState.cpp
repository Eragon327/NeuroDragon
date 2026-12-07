#include "neurodragon/nr/NrState.h"

namespace neurodragon::nr {

// Captured from the engine's own NVSDK_NGX_D3D12_Init* call (see RenderProbe.cpp).
unsigned long long gEngineAppId = 0;
std::wstring       gEngineDataPath;

} // namespace neurodragon::nr
