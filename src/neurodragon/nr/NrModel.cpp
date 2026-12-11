#include "neurodragon/nr/D3D12Bridge.h"

#include "neurodragon/Config.h"
#include "neurodragon/Log.h"
#include "neurodragon/nr/NrLog.h"
#include "neurodragon/utils/Gpu.h"
#include "neurodragon/utils/Utils.h"

#include "ll/api/i18n/I18n.h"
#include "ll/api/mod/NativeMod.h"

#include <Windows.h>

#include <atomic>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

// Minimal Authenticode check. wintrust.h supplies the two structures and the WTD_*
// constants; WinVerifyTrust itself is called through a pointer so the mod does not
// link a library it would otherwise never import.
#include <wintrust.h>

using ll::i18n_literals::operator""_tr;

namespace neurodragon::nr {
namespace {

// The one file name the NGX core loads the model from (docs/specs/nr.md 2.3).
constexpr char const*    kCanonicalName  = "nvngx_dlssnr.dll";
constexpr wchar_t const* kCanonicalNameW = L"nvngx_dlssnr.dll";

// The model builds live in <mod>/nr-runtime, one folder like fg-runtime for
// Streamline. What the folder holds is chosen by the build's own bytes, not by the
// name NVIDIA gave it - every build ships as nvngx_dlssnr.dll (docs/specs/nr.md
// "RTX 模型选择"). 'kLegacyName' is the name a 310.8-class build is archived under,
// and the one the selection reads as the runtime-path build.
constexpr char const* kLegacyName = "nvngx_dlssnr_310.8.dll";

// {00AAC56B-CD44-11d0-8CC2-00C04FC295EE}, WINTRUST_ACTION_GENERIC_VERIFY_V2.
// Spelled out so the mod does not reference the extern GUID (that would pull in
// wintrust.lib).
GUID const kGenericVerify = {0x00AAC56B, 0xCD44, 0x11d0, {0x8C, 0xC2, 0x00, 0xC0, 0x4F, 0xC2, 0x95, 0xEE}};

// Panel-facing strings are copied here once and read for the rest of the session.
// Plain buffers, no locking: each is written once - at load(), or on the render
// thread before the create it belongs to - and a torn read would only ever show a
// shorter name for one frame. The atomics order the scalars against the strings.
constexpr std::size_t kNameCapacity = 128;

#ifdef TEST
// Diagnostics build only (src/neurodragon/Test.h): NEURODRAGON_NR_SERIES=40 makes the
// model decision run as if the card were that generation, so the 40-series branch can
// be exercised on a 50-series machine (docs/specs/nr.md "RTX 模型选择"). The real
// reading stays in the [nr] gpu: line; the substitution gets its own line and never
// happens silently. Unset (or unparsable) = the card's own answer.
int forcedSeries() {
    wchar_t text[8]{};
    DWORD const length = ::GetEnvironmentVariableW(L"NEURODRAGON_NR_SERIES", text, 8);
    if (length == 0 || length >= 8) {
        return 0;
    }
    int const value = ::_wtoi(text);
    switch (value) {
    case 10:
    case 20:
    case 30:
    case 40:
    case 50:
        return value;
    default:
        return 0;
    }
}
#endif

// What the NGX core requires of a model file, measured 2026-12-09 on four builds
// (docs/specs/nr.md "RTX 模型选择"):
//   1. Authenticode - nvLoadSignedLibraryW() must accept the file. TheosRP's 310.8 and
//      ShortFuse's 310.8 both fail here; NVIDIA's own 310.8 and 310.9.16 pass.
//   2. Snippet metadata - "Snippet expects at least GPU arch 0x1B0" on EVERY NR build
//      tried, so 0x190 cards (RTX 20/30/40) are refused no matter which model is used.
// Only gate 1 is checkable from here, and only for diagnostics: the model the core
// loads is reported, not replaced.
enum class Signature {
    Unchecked, // not looked at yet (load() must not load the module this needs)
    Valid,     // WinVerifyTrust accepted it
    Invalid,   // modified or unsigned: the core refuses it before the arch gate
    Unknown,   // wintrust missing or the file vanished; nothing to conclude
};

char const* signatureName(Signature value) {
    switch (value) {
    case Signature::Valid:
        return "valid";
    case Signature::Invalid:
        return "invalid";
    case Signature::Unknown:
        return "unknown";
    default:
        return "unchecked";
    }
}

struct State {
    std::atomic<int>  gpuSeries{0};
    std::atomic<int>  reason{kModelAutoMissing};
    std::atomic<int>  signature{int(Signature::Unchecked)};
    std::atomic<bool> autoPicked{true};
    std::atomic<bool> renderKnown{false};
    std::atomic<bool> renderNvidia{true};
    std::atomic<int>  renderSeries{0};
    // The gate report runs once per process, before the first NR create.
    std::atomic<bool> gateReported{false};
    char              gpuDescription[kNameCapacity]{};
    char              renderDescription[kNameCapacity]{};
    char              modelFile[kNameCapacity]{};
};

State gState;

void copyName(char (&target)[kNameCapacity], std::string const& text) {
    std::size_t const length = text.size() < kNameCapacity - 1 ? text.size() : kNameCapacity - 1;
    std::memcpy(target, text.data(), length);
    target[length] = '\0';
}

std::filesystem::path utf8Path(std::string const& text) {
    // std::filesystem::u8path is deprecated in C++20; the names here are UTF-8 by
    // construction (they come from listNrModelFiles()).
    return std::filesystem::path(std::u8string(reinterpret_cast<char8_t const*>(text.data()), text.size()));
}

// Only the family the NGX core may load: never NeuroDragon.dll, SR's nvngx_dlss.dll
// or FG's nvngx_dlssg.dll, which share the same directories.
bool isLooseModelName(std::filesystem::path const& path) {
    std::wstring name = path.filename().wstring();
    for (wchar_t& c : name) {
        c = static_cast<wchar_t>(::towlower(static_cast<wint_t>(c)));
    }
    return name.rfind(L"nvngx_dlssnr", 0) == 0 && path.extension() == L".dll";
}

std::vector<std::filesystem::path> modelFilesIn(std::filesystem::path const& folder) {
    std::vector<std::filesystem::path> out;
    std::error_code                    error;
    for (auto const& entry : std::filesystem::directory_iterator(folder, error)) {
        if (error || !entry.is_regular_file(error)) {
            continue;
        }
        // nr-runtime is the mod's own folder: every .dll in it is a candidate, so a
        // build the player renamed by hand still reaches the picker.
        if (entry.path().extension() == L".dll") {
            out.push_back(entry.path());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

// The build the folder would use: the preferred name when present, else the first by
// name (modelFilesIn sorted it).
std::string pickName(std::vector<std::filesystem::path> const& files, char const* preferred) {
    std::string best;
    for (auto const& file : files) {
        std::string const name = utils::toUtf8(file.filename().wstring());
        if (name == preferred) {
            return name;
        }
        if (best.empty() || name < best) {
            best = name;
        }
    }
    return best;
}

// WinVerifyTrust over the file's Authenticode signature. Called from the NR create
// path only: wintrust.dll may not be loaded yet, and loading a module from the mod's
// load() deadlocks the client (EXP-0122/0123). By then the engine has loaded
// everything the render path needs, and NGX loads the model from the same call stack.
Signature signatureOf(std::filesystem::path const& path) {
    std::error_code error;
    if (!std::filesystem::exists(path, error)) {
        return Signature::Unknown;
    }

    HMODULE const module = ::LoadLibraryW(L"wintrust.dll");
    if (!module) {
        return Signature::Unknown;
    }
    using WinVerifyTrustFn = LONG(WINAPI*)(HWND, GUID*, void*);
    auto const verify      = reinterpret_cast<WinVerifyTrustFn>(::GetProcAddress(module, "WinVerifyTrust"));
    if (!verify) {
        return Signature::Unknown;
    }

    std::wstring const name = path.wstring();

    WINTRUST_FILE_INFO file{};
    file.cbStruct      = sizeof(file);
    file.pcwszFilePath = name.c_str();

    WINTRUST_DATA data{};
    data.cbStruct            = sizeof(data);
    data.dwUIChoice          = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE; // offline: never go to the network
    data.dwUnionChoice       = WTD_CHOICE_FILE;
    data.pFile               = &file;
    data.dwStateAction       = WTD_STATEACTION_VERIFY;
    data.dwProvFlags         = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_REVOCATION_CHECK_NONE;

    GUID       policy = kGenericVerify;
    LONG const status = verify(nullptr, &policy, &data);
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    verify(nullptr, &policy, &data);

    if (status == ERROR_SUCCESS) {
        return Signature::Valid;
    }
    nrLog(1, "[nr] model: WinVerifyTrust 0x%08X on \"%s\"", static_cast<unsigned>(status), utils::toUtf8(name).c_str());
    return Signature::Invalid;
}

// What load() decided; also what the start-up log line prints.
struct Choice {
    std::string source; // file in nr-runtime; "" = nothing to materialise
    std::string legacy; // the 310.8-class build the folder holds, for messages
    int         reason = kModelAutoMissing;
    bool        automatic = true;
    bool        replace = false;
};

Choice choose(std::filesystem::path const& folder, int series) {
    Choice choice;
    choice.automatic = true;

    auto const& configured = config::get().nr.modelFile;
    if (!configured.empty()) {
        std::error_code error;
        if (std::filesystem::exists(folder / utf8Path(configured), error) && !error) {
            choice.source    = configured;
            choice.reason    = kModelManual;
            choice.automatic = false;
            choice.replace   = true; // a manual pick wins over the materialised copy
            return choice;
        }
        // A stale pick must not stop the mod from loading: say so and fall through
        // to the automatic choice, which is what an empty pick would have done.
        log::write(1, "nr.warn.modelPickMissing"_tr(configured));
    }

    auto const                         files = modelFilesIn(folder);
    std::vector<std::filesystem::path> mainline;
    std::vector<std::filesystem::path> legacy;
    for (auto const& file : files) {
        switch (utils::nrModelKind(file)) {
        case utils::NrModelKind::Mainline:
            mainline.push_back(file);
            break;
        case utils::NrModelKind::Legacy:
            legacy.push_back(file);
            break;
        default:
            break;
        }
    }

    std::string const legacyPick   = pickName(legacy, kLegacyName);
    std::string const mainlinePick = pickName(mainline, kCanonicalName);
    bool const        legacyCard   = series >= 20 && series < 50;
    bool const        ada          = series == 40;
    choice.legacy                  = legacyPick;

    // 40 series (Ada) is the one generation where a 310.8-class build is the build that
    // works: the core refuses every model there (0x1B0 snippet floor) and the runtime
    // refuses the mainline, but accepts the 310.8 it was loaded from (EXP-0295/0296).
    // It wins over the mainline on purpose - a 40-series player who dropped both files
    // in should not have to know which one to delete.
    if (ada && !legacyPick.empty()) {
        choice.source = legacyPick;
        choice.reason = kModelLegacyRuntime;
        return choice;
    }

    if (!mainlinePick.empty()) {
        choice.source = mainlinePick;
        choice.reason = (series > 0 && series < 20) ? kModelTooOld : kModelAutoMainline;
        return choice;
    }

    // No mainline in nr-runtime: a 310.8-class build is the only candidate. On 20/30
    // it is untested, so nothing is placed and the panel says so instead of churning
    // 165 MB; 40 series already returned above.
    if (!legacyPick.empty()) {
        if (legacyCard) {
            choice.reason = kModelLegacyUnused;
            return choice;
        }
        choice.source = legacyPick;
        choice.reason = (series > 0 && series < 20) ? kModelTooOld : kModelAutoFallback;
        return choice;
    }

    choice.reason = legacyCard ? kModelAutoNoLegacy : kModelAutoMissing;
    return choice;
}

char const* reasonName(int reason) {
    switch (reason) {
    case kModelAutoNoLegacy:
        return "no-legacy-build";
    case kModelAutoMainline:
        return "mainline";
    case kModelAutoMissing:
        return "missing";
    case kModelManual:
        return "manual";
    case kModelTooOld:
        return "too-old";
    case kModelExeDir:
        return "exe-dir";
    case kModelAutoFallback:
        return "legacy-fallback";
    case kModelLegacyUnused:
        return "legacy-unusable";
    case kModelLegacyRuntime:
        return "legacy-runtime";
    default:
        return "unknown";
    }
}

// Moves one loose build into nr-runtime. The target name comes from the build's own
// bytes (utils::nrModelKind), not from the name it arrived with: that is what lets the
// two generations coexist - the vendor calls both of them nvngx_dlssnr.dll.
void archiveOne(std::filesystem::path const& source, std::filesystem::path const& folder, bool gameRoot) {
    std::string const sourceName = utils::toUtf8(source.filename().wstring());

    // The executable's own copy of a build already in nr-runtime is the mod's own
    // materialisation, not a loose file: leave it where the core looks, so a restart
    // does not delete and re-link 266 MB (materialise() then reports replaced=0).
    if (gameRoot) {
        for (auto const& existing : modelFilesIn(folder)) {
            if (utils::sameFileContent(existing, source)) {
                nrLog(
                    3,
                    "[nr] model: \"%s\" is the materialised copy of nr-runtime\\%s; left in place",
                    sourceName.c_str(),
                    utils::toUtf8(existing.filename().wstring()).c_str()
                );
                return;
            }
        }
    }

    auto const kind = utils::nrModelKind(source);

    // A game-directory build whose bytes match no measured build is left where the NGX
    // core already looks: moving it under an unrecognised name would take it out of
    // reach of both the automatic choice and the runtime path.
    if (gameRoot && kind == utils::NrModelKind::Other) {
        nrLog(
            1,
            "[nr] model: left \"%s\" next to the executable: unrecognised NR build (size/name match none of the "
            "measured builds)",
            sourceName.c_str()
        );
        return;
    }

    std::string const     archiveName = utils::nrModelArchiveName(source, kind);
    std::filesystem::path target      = folder / utf8Path(archiveName);
    std::error_code       error;
    if (std::filesystem::exists(target, error) && !error) {
        if (utils::sameFileContent(target, source)) {
            // Same file object (a hard link) or the same bytes: the folder already has
            // it, so the loose copy only adds a second directory entry.
            if (std::filesystem::remove(source, error) && !error) {
                nrLog(
                    3,
                    "[nr] model: \"%s\" is already nr-runtime\\%s; dropped the loose copy",
                    sourceName.c_str(),
                    archiveName.c_str()
                );
            }
            return;
        }
        target = utils::uniqueFileIn(target);
        if (target.empty()) {
            nrLog(
                1,
                "[nr] model: cannot archive \"%s\": every nr-runtime\\%s_* name is taken",
                sourceName.c_str(),
                archiveName.c_str()
            );
            return;
        }
    }

    unsigned long const code = utils::moveFile(source, target);
    if (code != 0) {
        nrLog(
            1,
            "[nr] model: cannot archive \"%s\" into nr-runtime (Win32 %lu); left in place",
            sourceName.c_str(),
            code
        );
        return;
    }
    nrLog(
        0,
        "[nr] model: archived \"%s\" -> nr-runtime\\%s kind=%s",
        sourceName.c_str(),
        utils::toUtf8(target.filename().wstring()).c_str(),
        utils::nrModelKindName(kind)
    );
}

// Archive pass, once per load, before the selection reads the folder. Sources are the
// mod folder root (where the install instructions used to put the build) and the
// executable's directory (a hand-placed build, or a copy an older version
// materialised). Only the nvngx_dlssnr family moves; SR, FG and NeuroDragon.dll stay.
void archiveLooseModels(std::filesystem::path const& modDir, std::filesystem::path const& folder) {
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    if (error) {
        nrLog(
            1,
            "[nr] model: cannot create \"%s\": %s",
            utils::toUtf8(folder.wstring()).c_str(),
            error.message().c_str()
        );
        return;
    }

    struct Origin {
        std::filesystem::path directory;
        bool                  gameRoot;
    };
    Origin const origins[] = {
        {modDir, false},
        {std::filesystem::path(utils::applicationDirectory()), true},
    };

    for (auto const& origin : origins) {
        if (origin.directory.empty()) {
            continue;
        }
        std::error_code listing;
        for (auto const& entry : std::filesystem::directory_iterator(origin.directory, listing)) {
            std::error_code entryError;
            if (listing || !entry.is_regular_file(entryError) || !isLooseModelName(entry.path())) {
                continue;
            }
            archiveOne(entry.path(), folder, origin.gameRoot);
        }
    }
}

// Places 'choice.source' next to the executable. A different build in place is
// replaced: nr-runtime is the player's statement of what should run, and the
// alternative - a stale 266 MB copy that silently wins - is how a "why is it still
// broken" report starts. An identical file is left alone (sameFileContent), so a
// restart does not delete and re-link 266 MB for nothing.
bool materialise(Choice& choice, std::filesystem::path const& folder) {
    if (choice.source.empty()) {
        // Nothing in nr-runtime: keep whatever is next to the executable (the player
        // may have put a build there by hand, or an older version did) and let the
        // create-time gate report what it thinks of it.
        std::filesystem::path const target = utils::applicationModelTarget();
        std::error_code             error;
        bool const                  present = !target.empty() && std::filesystem::exists(target, error) && !error;
        if (present) {
            choice.reason = kModelExeDir;
            copyName(gState.modelFile, "nvngx_dlssnr.dll (exe directory)");
        }
        return present;
    }

    std::filesystem::path const source = folder / utf8Path(choice.source);
    std::filesystem::path const target = utils::applicationModelTarget();
    choice.replace                     = !utils::sameFileContent(target, source);

    bool const ok = utils::ensureApplicationModel(source, choice.replace);
    if (ok) {
        copyName(gState.modelFile, choice.source);
    }
    return ok;
}

// Shared tail of both decisions: remember, log. 'series' is the generation the
// decision was made for (the render adapter's, once it is known), not the start-up
// guess - on a multi-GPU machine those two differ and the line is read as evidence.
void publish(Choice const& choice, int series, bool ok, Signature signature, char const* tag) {
    gState.reason.store(choice.reason);
    gState.signature.store(int(signature));
    gState.autoPicked.store(choice.automatic);

    nrLog(
        ok ? 0 : 1,
        "[nr] model: %s mode=%s series=%d pick=%s reason=%s signature=%s replaced=%d target=\"%s\"",
        tag,
        choice.automatic ? "auto" : "manual",
        series,
        choice.source.empty() ? "<none>" : choice.source.c_str(),
        reasonName(choice.reason),
        signatureName(signature),
        choice.replace ? 1 : 0,
        utils::toUtf8(utils::applicationModelTarget().wstring()).c_str()
    );
}

} // namespace

bool modelProvision() {
    auto const adapters = utils::nvidiaAdapters();
    int        series   = adapters.empty() ? 0 : adapters.front().series;

    if (adapters.empty()) {
        copyName(gState.gpuDescription, "");
        nrLog(1, "[nr] gpu: count=0 no NVIDIA display adapter; NR needs an RTX card (SR and FG follow the runtime)");
    } else {
        utils::GpuAdapter const& best = adapters.front();
        copyName(gState.gpuDescription, best.description);
        // Release-visible on purpose: a report from another machine is judged from
        // this line alone when NR misbehaves there.
        nrLog(
            0,
            "[nr] gpu: count=%zu desc=\"%s\" series=%d pci=%s",
            adapters.size(),
            best.description.c_str(),
            series,
            best.deviceId.c_str()
        );
        for (std::size_t i = 1; i < adapters.size(); ++i) {
            NR_DEBUG("[nr] gpu[%zu]: desc=\"%s\" series=%d", i, adapters[i].description.c_str(), adapters[i].series);
        }
    }
#ifdef TEST
    if (int const forced = forcedSeries(); forced != 0 && forced != series) {
        nrLog(
            0,
            "[nr] model: TEST series override: the gpu says %d, the model decision runs as %d (NEURODRAGON_NR_SERIES)",
            series,
            forced
        );
        series = forced;
    }
#endif
    gState.gpuSeries.store(series);

    auto const mod = ll::mod::NativeMod::current();
    if (!mod) {
        nrLog(2, "[nr] model: no mod instance");
        return false;
    }
    std::filesystem::path const modDir = utils::modDirectory(*mod);
    std::filesystem::path const folder = utils::nrRuntimeDirectory(*mod);

    // Loose builds move into the folder first, so the selection below only ever reads
    // one place and the vendor name collision is resolved once instead of per launch.
    archiveLooseModels(modDir, folder);

    Choice     choice = choose(folder, series);
    bool const ok     = materialise(choice, folder);
    // After materialise(): it can still turn "no source" into exe-dir.
    publish(choice, series, ok, Signature::Unchecked, "load");

    // Say which load path this card takes, once, in release. 40 series: the runtime path
    // with the 310.8-class build that was just placed (the core's refusal of it is
    // expected, not an error). Below 40: the core's architecture floor, which no
    // obtainable build moves (docs/specs/nr.md "RTX 模型选择").
    if (series == 40) {
        if (choice.reason == kModelLegacyRuntime) {
            nrLog(
                0,
                "[nr] model: 40 series runs the runtime path with \"%s\" (the core refuses this build; the "
                "runtime's own Init_Ext/CreateFeature create the feature)",
                choice.source.c_str()
            );
            log::write(0, "nr.info.legacyRuntime"_tr(choice.source));
        } else {
            nrLog(
                1,
                "[nr] model: 40 series needs a 310.8-class build in nr-runtime (pick=%s reason=%s); "
                "without one NGX creates no NR on this card",
                choice.source.empty() ? "<none>" : choice.source.c_str(),
                reasonName(choice.reason)
            );
            log::write(1, "nr.warn.legacyRuntimeMissing"_tr());
        }
    } else if (series >= 20 && series < 50) {
        nrLog(
            1,
            "[nr] model: NR is Blackwell-only: every NR snippet tested declares GPU architecture 0x1B0, "
            "a %d series card reports 0x190, and changing the model file cannot move that floor",
            series
        );
        log::write(1, "nr.warn.nrNeedsBlackwell"_tr(series));
    } else if (ok && choice.reason == kModelTooOld) {
        log::write(1, "nr.warn.gpuTooOld"_tr());
    } else if (choice.reason == kModelLegacyUnused) {
        log::write(1, "nr.warn.legacyModelUnusable"_tr(choice.legacy));
    }
    return ok;
}

void modelPrepareForCreate() {
    if (gState.gateReported.exchange(true, std::memory_order_acq_rel)) {
        return; // once per process
    }
    std::filesystem::path const target = utils::applicationModelTarget();
    Signature const             signature = signatureOf(target);
    gState.signature.store(int(signature));

    std::string const name = utils::toUtf8(target.filename().wstring());
    nrLog(4, "[nr] model: core gate 1: file=\"%s\" signature=%s", name.c_str(), signatureName(signature));
    if (signature == Signature::Invalid) {
        // Worth a player-facing line: this is the one gate a hand-placed build trips
        // over without any visible error of its own.
        log::write(1, "nr.warn.modelSignatureRejected"_tr(name));
    }
}

void modelNoteRenderAdapter(unsigned vendorId, unsigned deviceId, std::string const& description) {
    int const  reported = utils::seriesFromDescription(description);
    int        series   = reported;
#ifdef TEST
    // The diagnostics override has to reach this line too: the panel reads the render
    // adapter's generation, so a proxied 40-series run would otherwise show 50-series
    // hints (NEURODRAGON_NR_SERIES, see forcedSeries()).
    if (int const forced = forcedSeries(); forced != 0) {
        series = forced;
    }
#endif
    bool const nvidia  = vendorId == 0x10DE;
    int const  chosen  = gState.gpuSeries.load(std::memory_order_relaxed);
    bool const matches = nvidia && (series == 0 || chosen == 0 || series == chosen);

    copyName(gState.renderDescription, description);
    gState.renderSeries.store(series, std::memory_order_relaxed);
    gState.renderNvidia.store(nvidia, std::memory_order_relaxed);
    gState.renderKnown.store(true, std::memory_order_relaxed);

    nrLog(
        4,
        "[nr] render adapter: desc=\"%s\" vendor=0x%04X device=0x%04X series=%d%s chosenSeries=%d matches=%d",
        description.c_str(),
        vendorId & 0xFFFFu,
        deviceId & 0xFFFFu,
        series,
        series == reported ? "" : " (TEST override)",
        chosen,
        matches ? 1 : 0
    );
    if (!nvidia || matches) {
        // Non-NVIDIA: NGX has no NR for it and the create below reports the real code.
        return;
    }

    // The start-up guess named a different generation than the card that really
    // renders (multi-GPU machines, renamed adapters). Re-run the decision for it while
    // the core has not loaded a model - a file swap under a loaded DLL changes the
    // disk, not the process.
    if (::GetModuleHandleW(kCanonicalNameW) != nullptr) {
        nrLog(
            1,
            "[nr] model: render adapter is series %d but series %d was chosen and the model is already "
            "loaded; restart after placing the right build (this run keeps the loaded one)",
            series,
            chosen
        );
        return;
    }

    auto const mod = ll::mod::NativeMod::current();
    if (!mod) {
        return;
    }
    std::filesystem::path const folder = utils::nrRuntimeDirectory(*mod);

    Choice     choice = choose(folder, series);
    bool const ok     = materialise(choice, folder);
    publish(choice, series, ok, Signature::Unchecked, "re-picked");
}

void modelNoteCreateFailure(unsigned code) {
    // 0xBAD0000B = unable to initialize the feature. With both gates known, the line
    // below names the right one instead of leaving a bare code in the report.
    if (code != 0xBAD0000Bu) {
        return;
    }
    int const series = gState.renderKnown.load(std::memory_order_relaxed)
                           ? gState.renderSeries.load(std::memory_order_relaxed)
                           : gState.gpuSeries.load(std::memory_order_relaxed);
    auto const signature = Signature(gState.signature.load(std::memory_order_relaxed));
    char const* gate     = "unknown (see %TEMP%\\nvngx.log)";
    if (series == 40) {
        gate = "40 series: the runtime path refused it too (check the 310.8-class build and the NGX log)";
    } else if (signature == Signature::Invalid) {
        gate = "authenticode (the core refused the model file)";
    } else if (series >= 20 && series < 50) {
        gate = "gpu-arch (snippet declares 0x1B0; this card is below it)";
    }
    nrLog(
        2,
        "[nr] model: CreateFeature(0x12)=0x%08X after the model gate; series=%d signature=%s verdict=%s",
        code,
        series,
        signatureName(signature),
        gate
    );
}

NrModelInfo modelInfo() {
    NrModelInfo info;
    info.gpuDescription    = gState.gpuDescription;
    info.gpuSeries         = gState.gpuSeries.load(std::memory_order_relaxed);
    info.autoPicked        = gState.autoPicked.load(std::memory_order_relaxed);
    info.modelFile         = gState.modelFile;
    info.reason            = gState.reason.load(std::memory_order_relaxed);
    info.signature         = gState.signature.load(std::memory_order_relaxed);
    info.renderKnown       = gState.renderKnown.load(std::memory_order_relaxed);
    info.renderNvidia      = gState.renderNvidia.load(std::memory_order_relaxed);
    info.renderDescription = gState.renderDescription;
    info.renderSeries      = gState.renderSeries.load(std::memory_order_relaxed);
    return info;
}

} // namespace neurodragon::nr
