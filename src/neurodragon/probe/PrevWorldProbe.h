#pragma once

#include <cstdint>

// Release path since EXP-0250 (was a TEST-only probe in EXP-0248/0249).
//
// The game hands the previous frame's camera-relative world matrix to ActorPrepass as
// PrevWorld, and the shader then subtracts u_prevWorldPosOffset as it does for terrain,
// so every actor's previous position ends up one camera step off (EXP-0247: k = 1.063).
// EXP-0249 confirmed that generateFrame's render data carries the camera position that
// the previous transforms are relative to; EXP-0250 confirmed at run time that the world
// matrix sits at description +0 and the previous one at +64, and that the minecart's yaw
// flips by half a turn between frames. Both are corrected where the game hands the
// description to the frame extractor:
//
//  - previous transform moved from the previous camera to the current one;
//  - where the model turned half a turn between frames, the previous transform turned
//    the same way so both describe the same pose of a symmetric model;
//  - where the description's bones say the model's rigid body is offset from the model
//    origin, that offset is mirrored back so the flip does not move the mesh to the other
//    side (EXP-0258 located it, EXP-0259 A/B'd it at 4x, EXP-0260 released it).
//
// The description is the game's own memory: it is restored right after the call.
// Everything here is inactive until the draw has confirmed (against the TAA origin) that
// generateFrame's camera is the one the transforms are relative to.
namespace neurodragon::probe::prevworld {

void install(std::uintptr_t moduleBase);
void uninstall();

// Session-only A/B switches (panel, TEST builds).
bool fixEnabled();
void setFixEnabled(bool on);
#ifdef TEST
// The mesh-offset compensation is always on in a release build; the switch exists only to
// reproduce the unbuffered behaviour in a TEST A/B run and defaults to the shipped one.
bool pivotEnabled();
void setPivotEnabled(bool on);
#endif
bool flipFixEnabled();
void setFlipFixEnabled(bool on);
bool fixVerified();

/// From the createDeferredRenderingCameras hook.
void noteBuild(void const* self, void const* views);
/// From the TAAU declarator hook.
void noteDeclare(void const* camera);
/// From the TAAU draw hook: the frame's origins (current xyz, previous xyz) and its
/// camera-relative view-projection. Runs the source check and the periodic log.
void noteDraw(float const* camera6, float const* current16);

} // namespace neurodragon::probe::prevworld
