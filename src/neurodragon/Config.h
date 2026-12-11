#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace neurodragon::config {

// Latency modes for fg.reflex: 0 = off, 1 = low latency (sl::ReflexMode::eOff /
// eLowLatency). Low-latency-with-boost is retired: on 2026-12-08 the shipped runtime
// accepted the request and nothing a player could feel changed, and no part of this
// product can read back whether a driver applies it.
enum ReflexChoice : int { kReflexOff = 0, kReflexLowLatency = 1 };

// Runtime settings, stored as <mod dir>/config/config.json through ll::config
// (nlohmann::json via boost::pfr aggregate reflection): every field below is a
// real key. `version` is required by ll::config's concept; bump it whenever a key
// is added or removed, not only when a key's meaning changes - loadConfig only
// fills in missing fields when the version differs, so without a bump an older
// file is deserialised as-is and fails on the new keys. There is no value
// migration: v1's single-key `ui.openKey`/... are simply dropped and the four
// hotkeys start from their defaults again (v2 turned them into combinations).

// A fresh install must render exactly what vanilla would (2026-12-11, user): NR, the VV
// SR replacement, frame generation and RCAS sharpening all change the picture or the
// frame the player sees, so every one of them is opt-in. These names are the contract the
// panel starts from; the compile-time check after Config makes flipping one a deliberate
// act instead of a quiet drift back to "everything on out of the box" (the v0.1.0 shape,
// when NR was the whole mod).
inline constexpr bool kDefaultNrEnabled   = false;
inline constexpr bool kDefaultVvSrEnabled = false;
inline constexpr bool kDefaultSharpening  = false;
inline constexpr bool kDefaultFgEnabled   = false;

struct Nr {
    bool enabled = kDefaultNrEnabled;

    // Keep NR running outside a world (2026-12-11, user). The main menu still hands the
    // engine's NGX an evaluation every frame, so an enabled NR keeps paying its ~3.5 ms
    // for a black picture. Default off: leaving the level stops the evaluation, joining
    // one starts it again; this switch is only for players who want the menu covered.
    bool runInMenu = false;

    // Placement (docs/N), the position axis: 0 = before the engine's upscaler
    // (NR sees Color at the render size and its result becomes the upscaler's
    // input - the original behaviour); 1 = after it (NR sees the engine's Output
    // at the display size and writes the final HDR back into Output). Mutually
    // exclusive: one evaluation per frame. Switching rebuilds the feature.
    int placement = 0;

    // Only one composite exists: 6 = TRP Ratio resolve (highlights come from the
    // original, never from the network). The key stays so an old hand-edited file
    // loads; loadOrCreate() folds any other value to 6 at the config boundary
    // (the gain composite that used to be 5, and the "evaluate only" 0, are gone).
    int replace = 6;

    int   style           = 0;
    float intensity       = 1.0f;
    float localToneStrength = 1.0f;
    float localStructureStrength = 1.0f;
    // Runtime picker (docs/L 3.1): file name in the mod directory that is materialised
    // next to the game executable as nvngx_dlssnr.dll. Empty = the canonical name.
    // Read at load, so a change takes effect on the next start.
    std::string modelFile;

    // DLSSNR.SkinStructureStrength: 0..2, -1 = follow LocalStructureStrength
    // (the 310.x sentinel). Probed with Sweep=3 (docs/L P1): on Minecraft content
    // there was no visible difference at -1/0/1, and TRP ties this knob to its
    // automatic skin mask, which needs skin classification our inputs cannot carry.
    // Kept for the TEST build's probe; 1.0 = the old hardcoded value.
    float skinStructure   = 1.0f;
    int   depthInverted   = -1; // -1 = follow what the parameter object declares (create flag bit 3)

    // NR input scaling (docs/L batch 2): 50 / 66 / 100. The feature's work extent
    // becomes render size x percent while depth/MV guides stay full resolution and
    // the composite still writes the full-resolution picture - the 310.x contract
    // TRP uses. Anything else means 100.
    int   inputPercent    = 100;

    // DLSSNR.Hint.Render.Preset: 0 = default network, 1 = the previous one. Only
    // read at CreateFeature, so a change needs a restart (docs/L P2).
    int   networkPreset   = 0;

    // Split comparison (batch 1): 0 = off, 1 = the left part of the picture keeps
    // the engine's original colour while the right part is composited. Purely a
    // diagnostic - it is the only way to judge what NR did to a frame. Session-only:
    // loadOrCreate() clears it, so a forgotten seam never survives a restart (TRP's
    // Compare is session-only for the same reason).
    int   compare         = 0;
    float compareSplit    = 0.5f; // 0..1 of the width that stays original

    int sweep = 0; // TEST builds only: 1 = cycle Style 0..2 per window, 2 = Enabled
                   // freeze test, 3 = SkinStructure -1/0/1. A release build compiles the
                   // branches out, so a hand-edited value does nothing there.

    float mvecScale = -1.0f; // < 0 = derive from the render size (recommended)
    int   nrEncode  = -1;    // < 0 = TRP's encode (3); 0/1 = the earlier Reinhard A/B

    // TRP's reconstruction knobs (docs/D §6.16, "ratio resolve").
    float whitePoint       = 1.0f;
    float transferStrength = 1.0f;
    float colourStrength   = 1.0f;
    float maxRatio         = 2.0f;
    // TRP's "broad / detail" split of NR's change (in stops): the wide part of the
    // change and its local contrast can be scaled independently. 1.0 / 1.0 leaves the
    // result unchanged; only the ratio resolve uses them.
    float broad            = 1.0f;
    float detail           = 1.0f;
    // Adaptive exposure (docs/L 3.2): derive the white point from the scene's geometric
    // mean luminance instead of the constant above, so indoor and outdoor scenes reach
    // NR at a similar brightness. The bias is in EV (+ brightens NR's view).
    bool  adaptiveExposure = false;
    float exposureBias     = 0.0f;

    bool resetEveryFrame = false;   // NRReset: kills NR temporal history, diagnostic only
    bool srResetEveryFrame = false; // SRReset: wipes the engine DLSS history every frame, diagnostic only
    bool paramLog        = false; // TEST builds only: log every engine NGX parameter write
};

// Engine SR (DLSS feature 1) knobs. The internal resolution has two sides that
// must agree: the DLSS quality slot (which the engine turns into its input size)
// and the frame builder's scene factor (which the world render rect follows).
// One percentage drives both; the panel's choice applies immediately, without a
// window resize (docs/I §11).
struct Sr {
    // RT path only. 0 = follow the engine (Balanced 58% in practice). 33/50/58/66/100
    // = render and upscale at that ratio: the DLSS quality slot is set accordingly and
    // the frame builder's factor table entry is patched to the same value. Only the
    // ratios DLSS has a native slot for are offered (no 75%).
    //
    // VV cannot honour this: there the engine owns the render size and DLSS must be fed
    // exactly it (src/neurodragon/vv/VvSr.h), which is what `vvPercent` writes instead.
    int scalePercent = 0;

    // VV path only: the engine option `upscaling_percentage` (id 579), written live.
    // 0 = follow the engine (no write). 100 is a real value and turns the upscaler off
    // entirely, so there is no TAAU output for our SR to replace - the panel disables
    // itself in that state (EXP-0081).
    int vvPercent = 0;

    // VV path only: whether our DLSS replaces the engine's TAAU. On = our pipeline
    // writes arg10 and the engine's TAAU draw is skipped; off = the engine's own TAAU.
    // The RT path has no equivalent - there the engine owns DLSS and there is nothing
    // for us to switch.
    bool vvEnabled = kDefaultVvSrEnabled;

    // DLSS model preset request (NGX DLSS.Hint.Render.Preset.*): 0 = driver
    // default, 5/6 = legacy E/F, 10 = J, 11 = K, 12 = L, 13 = M. Written into all
    // six per-slot hints at CreateFeature, keeping the 0x80000000 bit the engine
    // sets. 0 is written too, so "driver default" actually clears a previous
    // choice (the parameter object is reused across feature builds).
    int preset = 0;

    // VV temporal jitter source: vv::sr::JitterSource (0 = zero, 1 = engine,
    // 2 = negated, 3 = previous). Persisted like every other panel setting.
    // Engine is the default requested by the user on 2026-11-15; EXP-0100 still
    // identifies Zero as the previously verified stable value.
    int jitterSource = 1;

    // RCAS sharpening of the frame the engine's DLSS produced (docs/K §2.2 ①,
    // docs/J §5: the DLSS "Sharpness" parameter is dead, so this is a real pass).
    // Runs after DLSS and before the engine's colour grading/UI, in a Reinhard-
    // encoded domain because the DLSS output is linear HDR (src/neurodragon/sr/
    // SrSharpening.h). Off by default: an image-changing post-process is opt-in.
    bool sharpening = kDefaultSharpening;
    // 0..1, TRP's default. Ignored while `sharpening` is false; 0 also records
    // nothing, so "on but 0" costs exactly what "off" costs. The value scales the
    // RCAS delta by 0..4x (see sr/SrSharpening.h), not only the lobe: the first
    // version scaled the lobe like TRP and measured 0.38/255 mean change.
    float sharpness = 0.672f;
};

struct Fg {
    // Changes apply to the running renderer; saving still requires the panel's
    // "Save as default". Invalid or missing frame inputs pass through.
    // Opt-in (2026-12-11, user): DLSS-G doubles the presented frames, so a fresh install
    // must not generate any until the player turns it on. A saved config from an older
    // build keeps whatever it says - only the defaults and a missing file change here.
    bool enabled = kDefaultFgEnabled;
    // Same world gate as NR (2026-12-11, user): off means leaving the level switches
    // DLSS-G off instead of leaving it requested-but-idle, and joining a world turns it
    // back on by itself. On would keep the main menu in generation mode for no picture.
    bool runInMenu = false;
    // Total presented frames per rendered frame, not the number of generated frames.
    // The renderer clamps this preference to the runtime's advertised capability.
    int multiplier = 2;
    // Follow the interval the game asks for. Only the frames this mod generates can be
    // resynced, so the value is forced to false while generation is off.
    bool followGameVsync = false;
    // Reflex low latency, off or on: it works with or without frame generation, and
    // generating switches it on because DLSS-G requires Reflex. The value matches
    // sl::ReflexMode so the options struct takes the field as-is.
    int reflex = kReflexOff;
};

/// The state that actually runs. Frame generation pulls in the latency mode it needs and
/// drops a VSync preference it cannot apply, so the panel draws this, "apply" stores this
/// and the renderer runs this - one value instead of a setting plus a hidden truth
/// (2026-12-08, user).
[[nodiscard]] inline Fg normalised(Fg fg) {
    // A file written while boost existed may still say 2.
    fg.reflex = fg.reflex >= kReflexLowLatency ? kReflexLowLatency : kReflexOff;
    if (fg.enabled) {
        fg.reflex = kReflexLowLatency;
    } else {
        fg.followGameVsync = false;
    }
    return fg;
}

struct Config;

// Default virtual-key codes of the four hotkeys. Named here so the panel's "reset
// to default", the overlay's fallback for a hand-edited config and the values below
// cannot drift apart.
inline constexpr int kDefaultOpenKey       = 0x23; // VK_END
inline constexpr int kDefaultNrKey         = 0xDB; // VK_OEM_4, '['
inline constexpr int kDefaultResetKey      = 0xDD; // VK_OEM_6, ']'
inline constexpr int kDefaultScreenshotKey = 0x71; // VK_F2 (Bedrock does not use it)

// Panel settings. Like everything else here: read once at load, written only by
// "Save as default" in the panel.
struct Ui {
    // Hotkeys are ordered combinations of Windows virtual-key codes (the order is
    // the press order, modifiers first - see input::KeyBind::make). An **empty
    // array is a real value**: the player unbound that slot. It is not the same as
    // "no record", which falls back to the defaults above. The panel key is the one
    // exception: it is the only way into the panel, so an empty value there is
    // repaired to the default (ui::parsePanelKeys).
    std::vector<int> openKeys{kDefaultOpenKey};
    std::vector<int> nrKeys{kDefaultNrKey};             // NR on/off
    std::vector<int> resetKeys{kDefaultResetKey};       // wipe NR + engine DLSS history once
    std::vector<int> screenshotKeys{kDefaultScreenshotKey};
};

struct Config {
    int version = 12;
    Nr  nr{};
    Sr  sr{};
    Fg  fg{};
    Ui  ui{};
};

// The compile-time half of the install-default rule (2026-12-11, user): constructing a
// default Config must describe vanilla rendering. If this fails, the change is violating
// the rule, not the check - name the user-facing reason in that commit.
static_assert(
    !Config{}.nr.enabled && !Config{}.fg.enabled && !Config{}.sr.vvEnabled && !Config{}.sr.sharpening,
    "a fresh install must render vanilla; NR / VV SR replacement / FG / RCAS are opt-in"
);

Config& get();

// The world gate in one place (2026-12-11, user): an enabled feature still needs a loaded
// level unless the player asked it to keep running in the main menu. Both the renderer
// (NR's evaluation gate, FG's requested mode) and the panel's live state call these, so
// "suspended outside a world" cannot be true in one place and false in another.
[[nodiscard]] inline bool nrActive(bool inWorld) {
    auto const& c = get();
    return c.nr.enabled && (c.nr.runInMenu || inWorld);
}

[[nodiscard]] inline bool fgActive(bool inWorld) {
    auto const& c = get();
    return c.fg.enabled && (c.fg.runInMenu || inWorld);
}

// Loads <mod dir>/config/config.json, creating it with the defaults above when
// it is missing or older than `version`. False only when the file cannot be
// written at all - a malformed file is repaired with the defaults.
bool loadOrCreate();

// Write config.json now ("Save as default" in the panel, and mod disable).
// There is no runtime read: the file is imported once at load and is write-only
// afterwards, so a file edited while the game runs has no effect until restart.
bool save();

} // namespace neurodragon::config
