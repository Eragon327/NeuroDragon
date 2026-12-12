#include "neurodragon/NeuroDragon.h"

#include "neurodragon/Config.h"
#include "neurodragon/Log.h"
#include "neurodragon/fg/FrameInputs.h"
#include "neurodragon/fg/HudlessProbe.h"
#include "neurodragon/fg/Streamline.h"
#include "neurodragon/fg/SwapchainProbe.h"
#include "neurodragon/nr/D3D12Bridge.h"
#include "neurodragon/probe/RenderProbe.h"
#include "neurodragon/probe/RuntimeOptions.h"
#include "neurodragon/probe/VvProbe.h"
#include "neurodragon/ui/Overlay.h"
#include "neurodragon/utils/Utils.h"
#include "neurodragon/vv/VvDlssSr.h"
#include "neurodragon/vv/VvSr.h"

#include "ll/api/event/EventBus.h"
#include "ll/api/event/player/PlayerJoinEvent.h"
#include "ll/api/i18n/I18n.h"
#include "ll/api/io/Logger.h"
#include "ll/api/mod/RegisterHelper.h"

#include <filesystem>

// One i18n idiom for the whole project: "key"_tr(args...) (docs/README.md 代码约定).
using ll::i18n_literals::operator""_tr;

namespace neurodragon {

NeuroDragon& NeuroDragon::getInstance() {
    static NeuroDragon instance;
    return instance;
}

bool NeuroDragon::load() {
    // Flush every info line straight to latest.log. LeviLamina's file sink buffers
    // by default (it flushes on level <= Off, i.e. never), which is the one thing a
    // stage marker must not do: the line written *before* a step that then stalls
    // for seconds has to be on disk while the game is stuck, otherwise a client
    // that has to be killed leaves no record of where it was. Flushing happens on
    // the loader's log thread, never on the render thread, so it cannot hitch a
    // frame.
    getSelf().getLogger().setFlushLevel(ll::io::LogLevel::Info);
    // Telemetry (heartbeats, per-frame inputs, periodic counters) goes to its own file,
    // <instance>/logs/NeuroDragon/diag-<start>.log, so latest.log keeps lifecycle and
    // state changes only. First thing in load(): the render thread logs from here on.
    utils::initDiagLogger(std::filesystem::path(utils::applicationDirectory()) / L"logs" / L"NeuroDragon");
    // TEST builds: debug lines (NR_DEBUG / ND_DEBUG / log::write(3)) go to the diagnostic
    // logger, which initDiagLogger() raises to debug level. latest.log keeps the default
    // level in both builds, so the probe lines no longer bury the user-facing ones.

    // F0-a: the renderer is already presenting when enable() runs (EXP-0117: first
    // flip at t=15.0 s, enable() at t=17.0 s), so the DXGI factory hook has to be
    // installed at the earliest point the mod controls. It sits after the log-level
    // block on purpose: installed before it, the probe's own install line was written
    // at debug level while debug was still off and vanished from latest.log.
    //
    // Streamline's slInit is deliberately NOT called here: load() runs under the
    // loader lock and LoadLibrary/WinVerifyTrust from it deadlocked the client
    // (EXP-0122/0123: 0-byte log, no window, same with the mod disabled). The probe
    // runs it on the first *game* factory call instead, still before the swap chain.
    fg::probe::install(getSelf().getModDir().wstring());

    // Everything the release build prints goes through lang/<locale>.json, so the
    // catalogue must be in place before the first message (the model bootstrap
    // below already speaks i18n).
    if (!ll::i18n::getInstance().load(getSelf().getLangDir())) {
        getSelf().getLogger().error("Could not load lang/ from {}", getSelf().getLangDir().string());
    }

    // config/config.json (ll::config): NR is the only feature of this mod, so a
    // missing or outdated file is repaired with the defaults rather than skipped.
    if (!config::loadOrCreate()) {
        getSelf().getLogger().error("Could not write config/config.json; NR cannot start");
        return false;
    }
    // The NGX core only looks for the NR model (a) next to the game executable and
    // (b) in the directories handed to NVSDK_NGX_D3D12_Init* through
    // FeatureCommonInfo::PathListInfo. Verified 2026-10-22 with ngx_probe on one
    // machine, one variable at a time: the process loader search directory
    // (SetDllDirectoryW), the working directory, AddDllDirectory and the NGX data
    // path all answer 0xBAD0000B ("UnableToInitializeFeature").
    //
    // So the model travels inside the mod folder and is materialised next to the
    // executable at load time: hard link (same volume: no bytes copied, no extra
    // disk use) -> copy -> a message that says exactly what to do by hand.
    //
    // The NGX core applies two gates to a model build (docs/specs/nr.md "RTX 模型
    // 选择", measured 2026-12-09): its Authenticode signature, and the GPU arch the
    // snippet's own metadata demands (0x1B0 = Blackwell, i.e. the mainline build is
    // 50-series only). nr::modelProvision() places the mainline here - load() must
    // not load the module the signature gate needs (EXP-0122/0123) - logs the GPU,
    // and the first NR creation verifies a compatible build before swapping it in.
    // The two NGX feature runtimes (nvngx_dlss.dll / nvngx_dlssg.dll) ride inside the
    // package and are materialised next to the executable here, before anything asks NGX
    // for a feature: NGX only looks for them in the application directory, and the
    // driver's fallback nvngx_dlssg.dll is old enough to cap frame generation at 2x
    // (measured 310.2.1 against the shipped 310.9.16, 2026-12-12). A file the player
    // already put there wins - vendor/ngx/README.md has the licence reasoning.
    for (auto const* ngxName : { "nvngx_dlss.dll", "nvngx_dlssg.dll" }) {
        utils::ensureApplicationRuntime(utils::ngxRuntimeDirectory(getSelf()) / ngxName);
    }

    if (!nr::modelProvision()) {
        // The model belongs to NR alone: DLSS SR and frame generation never load it.
        // Failing the whole mod over a missing model took those features down with it,
        // which is exactly what a player who never wanted NR must not lose. Converge
        // the failure to "NR unavailable for this run": record the flag every NR
        // start gate reads, say so once, and keep loading.
        nr::markModelUnavailable();
        // A player who never asked for NR should not be warned on every start; the
        // mod still loads either way.
        log::write(config::get().nr.enabled ? 1 : 0, "nr.info.continueWithoutModel"_tr());
    }

    return true;
}

bool NeuroDragon::enable() {
    // F0-b: the hudless copy path (F2: a per-frame input, not a BMP probe).
    fg::hudless::install();
    // F2: the per-present frame-input marker (constants + Depth/MV/HUD-less tags, DLSS-G
    // stays eOff).
    fg::inputs::install();

    // Locate + hook dragon::framerenderer::modules::taau without any PDB.
    probe::install();

    // Vibrant Visuals reconnaissance: a read-only hook on the same `taau` function
    // that shows whether the VV upscaler is live and with which numbers
    // (docs/O-vv-path.md). It touches nothing the game owns.
    probe::vv::install();

#ifdef TEST
    // A2 groundwork: switch the engine out of the TAAU branch through its own option
    // registry instead of editing options.txt. Explicitly opt-in through a marker file
    // so a TEST build used for other diagnostics keeps the engine as it is. Both
    // locations are checked because `getModDir()` has not been observed in this
    // context yet: the mod's own config folder and the game root next to the exe.
    {
        std::error_code error;
        auto const      modFlag =
            std::filesystem::path(getSelf().getModDir()) / "config" / "force_bilinear.flag";
        auto const gameFlag =
            std::filesystem::path(utils::applicationDirectory()) / "force_bilinear.flag";
        bool const modSet  = std::filesystem::exists(modFlag, error);
        bool const gameSet = std::filesystem::exists(gameFlag, error);
        utils::logger().info(
            "[vv] options: marker '{}' present={} (mod dir '{}'), '{}' present={}",
            modFlag.string(),
            modSet ? 1 : 0,
            getSelf().getModDir().string(),
            gameFlag.string(),
            gameSet ? 1 : 0
        );
        if (modSet || gameSet) {
            probe::options::requestBilinear();
        }
    }
#endif

    // The semantic dump is only meaningful inside a world (the main menu leaves the
    // render-resolution textures empty), so it is armed by the join event instead of a
    // frame counter.
    ll::event::EventBus::getInstance().emplaceListener<ll::event::PlayerJoinEvent>(
        [](ll::event::PlayerJoinEvent&) { probe::vv::noteWorldEntered(); }
    );

    // Screenshots go to the game root (`<version>/screenshots`, a sibling of `mods/`
    // and `logs/`) rather than inside the mod folder: that top-level folder is where
    // a player already looks for the game's own output, and the mod directory stays
    // the mod's. applicationDirectory() is the executable's folder, so the path is
    // absolute - the same string the chat notice shows and latest.log records.
    ui::Overlay::getInstance().setScreenshotDirectory(
        (std::filesystem::path(utils::applicationDirectory()) / "screenshots").wstring()
    );

    // The panel is not essential to NR: if the game window is not up yet the probe
    // watcher retries it in the background. install() writes its own stage pair - the
    // temporary objects that find Present are the slow part of enable(), but since
    // 2026-10-23 that is 375 ms (a D3D12 device + flip chain) instead of the 3.5-4.9 s
    // the temporary D3D11 device cost when it was destroyed.
    if (!ui::Overlay::getInstance().install()) {
        getSelf().getLogger().warn("overlay: not installed yet; the probe watcher will retry");
    }
    return true;
}

bool NeuroDragon::disable() {
    // F2 order: the frame inputs go first (they name SR textures and a DLSS-G fence),
    // then the panel that calls the marker, then the resources themselves. Nothing here
    // waits on the GPU on purpose - the process keeps its GPU objects (see below).
    fg::inputs::uninstall();
    // Take the panel down first: it owns the window procedure, the Present hook and
    // the ExecuteCommandLists hook the hudless probe records into.
    ui::Overlay::getInstance().uninstall();
    // Then release the copy probe's D3D12 objects, then the F0 factory detours.
    fg::hudless::uninstall();
    fg::probe::uninstall();
    // Stop the product action first: the render thread may still be recording an
    // injected list, and vv::sr::release() waits for that record before freeing the
    // textures/PSO. Releasing first left the DLSS evaluate reading a dead colorHalf at
    // exit (EXP-0085 crash inside nvwgf2umx).
    vv::sr::setEnabled(false);
    vv::sr::release();
    vv::dlss::releaseSr();
    probe::vv::uninstall();
    probe::uninstall();
    // Release DLSS-G before the NGX instance manager is destroyed during DLL unload.
    // Unload the feature first so the full SL shutdown does not repeat EXP-0131's
    // loaded-feature wait; the interposer stays loaded for the proxy chain.
    fg::streamline::unloadDlssg();
    return true;
}

} // namespace neurodragon

LL_REGISTER_MOD(neurodragon::NeuroDragon, neurodragon::NeuroDragon::getInstance());
