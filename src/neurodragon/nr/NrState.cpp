#include "neurodragon/nr/NrState.h"

namespace neurodragon::nr {

// Captured from the engine's own NVSDK_NGX_D3D12_Init* call (see RenderProbe.cpp).
unsigned long long gEngineAppId = 0;
std::wstring       gEngineDataPath;

// HDR -> LDR encode (item 2 of §6.14): the network expects display-referred
// input, but the engine's Color is linear HDR (peaks around 69). This pass writes
// a Reinhard + gamma 2.2 copy of the 1485x835 region into its own texture; the
// feature reads that instead of the engine's Color.
// ---------------------------------------------------------------------------
int gWindowIndex = -1;

// The resource we most recently handed the engine's own DLSS as "Color", and
// which domain its pixels are in. Dumped once per measurement window so a frozen
// picture can be attributed: stale here = our write stopped; fresh here but the
// engine's Output is stale = the upscaler is the one not updating.
void* gFedResource = nullptr;

int   gFedDomain   = 0; // 0 = linear HDR, 1 = display-encoded

unsigned gFedWidth  = 0;

unsigned gFedHeight = 0;

unsigned gFedFormat = 0;

// Ladder-owned switch: while set, the detour records no NR and leaves Color alone
// (docs/specs/vv.md §38). Reset to false whenever the ladder returns to Full.
std::atomic<bool> gBypass{false};

// The engine writes "Color" into its parameter object ONCE (docs/D §6.16), so from
// the first swap onwards the object keeps handing back OUR texture. Compositing
// onto whatever the object currently says is therefore a feedback loop: every
// frame would blend into the previous frame's output, and any old content (a
// previous view, a held item) would stay on screen almost forever. Keep the
// engine's own resource here and always composite onto that one.
std::atomic_bool gEngineResetPending{false};

// Hand-back bookkeeping (docs/L 1.5): switching NR off or unloading must not leave
// the engine's parameter object pointing at our texture - that is a frozen picture at
// best and a released resource at worst. `gEngineColor` is the engine's own Color as
// seen before our first swap; `gSwapParams` is the object we wrote into.
void* gEngineColor  = nullptr;

void* gSwapParams   = nullptr;

bool  gColorSwapped = false;

bool  gColorEchoLogged = false; // one-shot probe: engine handed our own texture back

// One-shot history wipe requested by the ui.resetKey hotkey (docs/L 1.5). The next
// evaluation consumes it, so holding the key down does not erase the history every
// frame; the NR switch and the engine DLSS are both reset from the same flag.
std::atomic_bool gResetRequested{false};

// Last evaluation's parameters, published for the panel's "this frame" block
// (docs/L 1.2). Double buffered with a seqlock: the render thread never blocks, and
// a reader that catches a write in progress retries instead of showing half a row.
NrFrameParams         gParamSlots[2]{};

std::atomic<unsigned> gParamCurrent{0};

std::atomic<unsigned> gParamSeq{0};

ID3D12RootSignature* gEncodeRoot = nullptr;

ID3D12PipelineState*  gEncodePso    = nullptr;

ID3D12DescriptorHeap* gEncodeHeap   = nullptr;

ID3D12Resource*       gEncodedColor = nullptr;

ID3D12Resource*       gDecodedColor = nullptr;

// 1x1 white point maintained by the exposure pass (docs/L 3.2). Tiny and kept across
// unloads like the PSO; only the "valid" flag resets, so the first frame after a
// rebuild snaps instead of smoothing from a stale value.
ID3D12Resource* gExposure      = nullptr;

bool            gExposureIsSrv = false;

bool            gExposureValid = false;

std::uint64_t   gExposureTick  = 0;

// Replace=3 borrows the engine's Color for one frame: pixels are saved here and
UINT gEncodeStride = 0;

bool gEncodedIsSrv = false;

bool gDecodedIsSrv = false;

NrState gNr;

EngineFrame gEngineFrame;

// Objects a rebuild replaced. They may still be referenced by command lists the GPU
// has not finished, so they are released only after a fence says the queue is idle;
// when the queue is unknown they are kept, because a leak costs memory once while a
// release-while-busy costs the whole session (docs/D §6.16).
void*                        gGameQueue = nullptr;

std::vector<void*>           gRetiredFeatures;

std::vector<ID3D12Resource*> gRetiredResources;

// The composite's fade-in counter, reset by a rebuild so a feature without history
// is not multiplied in at full strength on its first frame.
unsigned gCompositeRamp = 0;

// Written by the panel's "Save as default" (render thread), consumed by the
// evaluation hook. One shot on purpose: a request that arrives before NR ever
// created anything must not unload a feature created afterwards.
std::atomic_bool gUnloadRequested{false};

// The NR model is materialised next to the executable by utils::ensureApplicationModel
// during load(). A missing model (or an unwritable game directory) only takes NR down:
// DLSS SR and frame generation never touch it, so load() records the failure here and
// keeps the mod loading. Every NR start gate reads this flag, and the panel reports it
// instead of leaving NR "configured, never created" without an explanation.
namespace {
std::atomic_bool gModelAvailable{true};
} // namespace

bool modelAvailable() { return gModelAvailable.load(std::memory_order_relaxed); }

void markModelUnavailable() { gModelAvailable.store(false, std::memory_order_relaxed); }

} // namespace neurodragon::nr
