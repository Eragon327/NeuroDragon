#pragma once

#include "ll/api/io/Logger.h"
#include "ll/api/mod/NativeMod.h"

#include <Windows.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace neurodragon::utils {

// The only output path of this mod: LeviLamina's logger for this mod. Nothing
// writes to stdout, a file or the debugger directly.
ll::io::Logger& logger();

// Diagnostic logger: writes to <instance>/logs/NeuroDragon/diag-<date>.log.
// initDiagLogger() must be called once from load() before the first render-thread
// frame; until then diagLogger() falls back to logger(). Unlike logger(), this
// path is for high-frequency telemetry (heartbeats, per-frame inputs, periodic
// counters) that is useful for debugging but too verbose for latest.log.
void             initDiagLogger(std::filesystem::path const& dir);
ll::io::Logger&  diagLogger();

// Debug line in fmt style ("{}"). In a TEST build it goes to the diagnostic
// logger (diagLogger); in a release build the macro compiles to nothing.
#ifdef TEST
#    define ND_DEBUG(...) ::neurodragon::utils::diagLogger().debug(__VA_ARGS__)
#else
#    define ND_DEBUG(...) ((void) 0)
#endif

std::wstring applicationDirectory();

// UTF-8 form of a wide string (file names, DXGI adapter descriptions). Invalid
// sequences become '?': every use is a log line or a panel row, never a path we
// then reopen.
std::string toUtf8(std::wstring_view text);

std::string fileSizeText(std::filesystem::path const& path);

// The path the NGX core reads the NR model from: the executable's own directory
// under the one name the core accepts (nvngx_dlssnr.dll).
std::filesystem::path applicationModelTarget();

// The mod's own directory, absolute when the filesystem answers. LeviLamina hands
// out a relative "./mods/NeuroDragon" and fg-runtime already had to absolutise it.
std::filesystem::path modDirectory(ll::mod::NativeMod& mod);

// <mod>/nr-runtime: where the NR model builds live now, one folder the way
// fg-runtime holds Streamline. The NGX core still reads the model from the
// executable's directory, so the chosen build is materialised there; this folder is
// the source of truth the panel and the selection read.
std::filesystem::path nrRuntimeDirectory(ll::mod::NativeMod& mod);

// <mod>/ngx: the NGX feature runtimes that ride inside the package (nvngx_dlss.dll,
// nvngx_dlssg.dll). NGX only loads them from the executable's own directory, so
// load() materialises them there. They are the two NVIDIA binaries this project
// may redistribute as part of the mod; the NR model is not one of them
// (vendor/ngx/README.md).
std::filesystem::path ngxRuntimeDirectory(ll::mod::NativeMod& mod);

// Hard link (same volume: no bytes copied) then copy 'source' next to the executable
// under its own file name. A file the player already put there is kept, never
// replaced. Returns true when the target exists afterwards.
bool ensureApplicationRuntime(std::filesystem::path const& source);

// What a model build is, decided by its bytes first and by its name only as a
// fallback. Every NR build NVIDIA ships is called nvngx_dlssnr.dll, so the name
// cannot say which generation it serves; the measured builds differ in size instead
// (docs/specs/nr.md "RTX 模型选择"):
//   266,424,944 B  310.9.16, core path on a 0x1B0 card
//   165,840,496 B  310.8 stock and TheosRP Standard, runtime path on a 0x190 card
//   165,830,144 B  ShortFuse 310.8 (unsigned; the core refuses it)
enum class NrModelKind {
    Mainline, // the vendor-named build; core path
    Legacy,   // a 310.8-class build; runtime path (40 series)
    Other,    // unrecognised: listed for a manual pick, never auto-chosen
};
NrModelKind nrModelKind(std::filesystem::path const& path);
char const* nrModelKindName(NrModelKind kind);

// The name a build is archived under inside nr-runtime: nvngx_dlssnr.dll for the
// mainline, nvngx_dlssnr_310.8.dll for a 310.8-class build (the suffix the selection
// already reads), and the file's own name for anything unrecognised.
std::string nrModelArchiveName(std::filesystem::path const& path, NrModelKind kind);

// Moves a file into place, cross-volume included (MoveFileExW's COPY_ALLOWED), so a
// build can travel from the game directory into the mod folder on another drive.
// Returns 0 on success, otherwise the Win32 error; the caller leaves the source be.
unsigned long moveFile(std::filesystem::path const& source, std::filesystem::path const& target);

// A free sibling of 'target': the target itself when unused, else
// <stem>_2<ext>, <stem>_3<ext>, ... Empty when every candidate is taken.
std::filesystem::path uniqueFileIn(std::filesystem::path const& target);

// Same bytes, as far as 266 MB allow without hashing: the same file object (a hard
// link shares it) or the same size and last-write time (CopyFileW preserves both).
// Used to skip a pointless delete+link every start.
bool sameFileContent(std::filesystem::path const& a, std::filesystem::path const& b);

// Materialises the NR model next to the game executable under the name the NGX core
// looks for (`nvngx_dlssnr.dll`). 'source' is the build inside nr-runtime (the panel
// can pick among several); 'replaceExisting' replaces an already materialised copy so
// a different pick takes effect on the next start.
bool ensureApplicationModel(std::filesystem::path const& source, bool replaceExisting);

// File names in nr-runtime, UTF-8, sorted, the canonical `nvngx_dlssnr.dll` left out
// (it is the picker's "default" row). The folder is the mod's own, so every .dll in it
// is a candidate - an archived build keeps the name the selection understands.
std::vector<std::string> listNrModelFiles();

} // namespace neurodragon::utils
