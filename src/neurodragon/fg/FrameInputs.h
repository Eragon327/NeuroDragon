#pragma once

#include "neurodragon/fg/Streamline.h"

namespace neurodragon::vv::sr {
struct FrameSnapshot;
}

namespace neurodragon::fg::inputs {

/// EXP-0243: out32[0..15] = the current-clip -> previous-clip matrix sent to DLSS-G,
/// out32[16..31] = the same with the rotation reversed (row-major, row vectors).
/// False when the snapshot cannot be decoded. Only the matrix fields are read.
bool reprojection(vv::sr::FrameSnapshot const& snapshot, float* out16);

/// F2/F3: mark Depth / MotionVectors for one frame and let DLSS-G intercept the final
/// backbuffer for colour. F3 switches DLSS-G and Reflex only after a successful tag,
/// never on an invalid frame and never repeatedly.
/// setEnabled changes the request for the next flip; it does not alter this frame's tags.
#ifdef TEST
/// Log clip-to-previous matrices for one adjacent pair of successfully tagged real frames.
void requestMatrixPair();
/// EXP-0239: capture up to 4 adjacent pairs automatically while the camera yaws and translates.
void armTurnPairs();
/// EXP-0238: factor on the camera-origin delta inside clipToPrevClip, session-only.
/// 0 = +1 (release), 1 = -1 (flipped), 2 = -8 (exaggerated control).
void setTranslationMode(unsigned mode);
[[nodiscard]] unsigned translationMode();
#endif

void setEnabled(bool enabled);
[[nodiscard]] bool enabled();
/// `reflexMode` is a config::ReflexChoice value: what to ask for while no frames are
/// being generated. Generating raises it to at least low latency by itself.
void setLatencyPreferences(bool followGameVsync, int reflexMode);
[[nodiscard]] bool followGameVsync();

/// What the proxy Present hook did with the game's VSync interval on the last frame the
/// runtime generated for. `Idle` until such a frame exists, so the panel reads back
/// "nothing generated yet" instead of claiming a policy while generation is off
/// (2026-12-08).
enum class Sync : unsigned { Idle, Followed, Unsynced };
[[nodiscard]] Sync syncMode();
void               publishSyncMode(Sync mode);

/// True only while the current flip's constants/tag succeeded and FG was requested.
/// The proxy Present hook applies the FG VSync policy only to these frames.
[[nodiscard]] bool frameReady();
///
/// Frame identity: one token per DXGI Present, with SL owning the frame index (EXP-0189).
/// It is deliberately NOT taken per ExecuteCommandLists call (the engine submits several
/// times per frame; a token each would trade frames).
void install();
void uninstall();

/// Called once per frame from the engine's `$flip` entry (fg/Flip.cpp), *before* the
/// original flip - i.e. before Streamline's proxy Present, which is the boundary DLSS-G
/// wants for constants and tags. The overlay's Present hook is inside that proxy and is
/// therefore too late; it no longer calls this.
///
/// Acquires the frame token, refreshes the cached DLSS-G input fence, reads the chain's
/// current back-buffer index (DLSS-G requires that call), and submits constants + the
/// Depth/MV tags when this frame's inputs are fresh. Every early return leaves the
/// original flip untouched.
void presentFrame(void* swapChain);

/// EXP-0190: bracket the engine's flip (and therefore Streamline's proxy Present)
/// with the PCL present markers. DLSS-G matches the common constants to the
/// presented frame by the frame index carried in these markers; without them the
/// plugin reports the constants as missing. Uses the token acquired by the same
/// flip's presentFrame; a no-op when PCL or the token is unavailable.
void presentMarker(bool start);

/// EXP-0192: call Reflex sleep once per presented frame after Present returns. No-op
/// unless Reflex is available and this flip has a token.
void reflexSleep();

/// Called from the overlay's ExecuteCommandLists hook when the submission is about to
/// be cut and the SR prep pass will rewrite the shared Depth/MV textures. A no-op when
/// DLSS-G never reported a fence or its value is 0.
void awaitInputsFence(void* queue);

/// What the panel and its `[ui] fg panel` log line show. Computed from read-backs only:
/// the Streamline status and this module's last per-flip outcome - never the draft.
enum class FgState : unsigned {
    Unavailable = 0, ///< DLSS-G cannot run on this system/install; `reason` says why
    Off,             ///< not requested
    Waiting,         ///< requested, available, but this frame is not generating; `reason` says why
    Active,          ///< generating: accepted, fresh inputs, presented >= 2
};

struct PanelState {
    FgState               state{FgState::Unavailable};
    char const*           reason{"not-started"}; ///< stable token; text is `ui.fg.why.<token>`
    bool                  requested{};
    unsigned              requestedMultiplier{};
    streamline::DlssgStatus dlssg{};
};

[[nodiscard]] char const* stateToken(FgState state);

/// Thread-safe; cheap enough for once per panel frame.
[[nodiscard]] PanelState panelState();

/// resize / disable: drop the cached fence and any pending input *before* the
/// resources they name are released.
void invalidate(char const* why);

} // namespace neurodragon::fg::inputs
