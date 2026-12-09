#include "neurodragon/utils/Utils.h"

#include "neurodragon/Log.h"
#include "neurodragon/Test.h"

#include "ll/api/i18n/I18n.h"

#include <algorithm>
#include <cwctype>
#include <system_error>

namespace neurodragon::log {

void write(int level, std::string_view message) {
    auto& log = utils::logger();
    switch (level) {
    case 3:
        // Diagnostics never reach a release build (src/neurodragon/Test.h). The
        // call sites are already compiled out; this is the choke point that keeps
        // an accidental level-3 write out of a shipped log too.
#ifdef TEST
        log.debug("{}", message);
#endif
        break;
    case 2:
        log.error("{}", message);
        break;
    case 1:
        log.warn("{}", message);
        break;
    default:
        log.info("{}", message);
        break;
    }
}

void writeKeyArgs(int level, std::string_view key, fmt::format_args args) {
    std::string_view const pattern = ll::i18n::getInstance().get(key, {});
    if (pattern.empty()) {
        // No translation: make that obvious instead of printing nothing.
        write(level, fmt::format("missing i18n: {}", key));
        return;
    }
    write(level, fmt::vformat(pattern, args));
}

std::string text(std::string_view key) {
    std::string_view const pattern = ll::i18n::getInstance().get(key, {});
    return pattern.empty() ? std::string{key} : std::string{pattern};
}

} // namespace neurodragon::log

using namespace ll::i18n_literals;

namespace neurodragon::utils {

ll::io::Logger& logger() {
    // NativeMod::current() takes the ModManagerRegistry lock. disable() holds that
    // lock while waiting for in-flight rendering, so a render/SL log call would
    // deadlock the shutdown (EXP-0172 dump). The mod is pinned, so cache the logger
    // on the first normal call and keep using it through disable.
    static ll::io::Logger* cached = &ll::mod::NativeMod::current()->getLogger();
    return *cached;
}

// Directory of the running executable, with a trailing separator.
std::wstring applicationDirectory() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        DWORD const length = ::GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0) {
            return {};
        }
        if (length < path.size()) {
            path.resize(length);
            break;
        }
        path.resize(path.size() * 2);
    }
    std::size_t const slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return {};
    }
    path.resize(slash + 1);
    return path;
}

std::string fileSizeText(std::filesystem::path const& path) {
    std::error_code error;
    auto const      size = std::filesystem::file_size(path, error);
    if (error) {
        return "?";
    }
    return std::to_string(size / (1024 * 1024)) + " MB";
}

std::string toUtf8(std::wstring_view text) {
    if (text.empty()) {
        return {};
    }
    int const needed = ::WideCharToMultiByte(
        CP_UTF8,
        0,
        text.data(),
        static_cast<int>(text.size()),
        nullptr,
        0,
        nullptr,
        nullptr
    );
    if (needed <= 0) {
        return {};
    }
    std::string utf8(static_cast<std::size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), utf8.data(), needed, nullptr, nullptr);
    return utf8;
}

std::filesystem::path applicationModelTarget() {
    std::wstring const directory = applicationDirectory();
    if (directory.empty()) {
        return {};
    }
    return std::filesystem::path(directory) / L"nvngx_dlssnr.dll";
}

bool sameFileContent(std::filesystem::path const& a, std::filesystem::path const& b) {
    std::error_code aError;
    std::error_code bError;
    if (!std::filesystem::exists(a, aError) || !std::filesystem::exists(b, bError)) {
        return false;
    }
    // A hard link is the same file object, which is the common case here (the mod
    // links the model next to the executable). BY_HANDLE_FILE_INFORMATION also
    // answers for a copy that landed on another volume: it then differs, but size
    // and last-write time still match, so the second test covers it.
    auto const identity = [](std::filesystem::path const& path, unsigned long long& index, unsigned long long& size) {
        HANDLE const handle = ::CreateFileW(
            path.c_str(),
            FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS,
            nullptr
        );
        if (handle == INVALID_HANDLE_VALUE) {
            return false;
        }
        BY_HANDLE_FILE_INFORMATION info{};
        bool const              ok = ::GetFileInformationByHandle(handle, &info) != 0;
        ::CloseHandle(handle);
        if (!ok) {
            return false;
        }
        index = (static_cast<unsigned long long>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
        size  = (static_cast<unsigned long long>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        return true;
    };
    unsigned long long aIndex = 0;
    unsigned long long aSize  = 0;
    unsigned long long bIndex = 0;
    unsigned long long bSize  = 0;
    if (identity(a, aIndex, aSize) && identity(b, bIndex, bSize) && aIndex == bIndex && aSize == bSize) {
        return true;
    }
    auto const aTime = std::filesystem::last_write_time(a, aError);
    auto const bTime = std::filesystem::last_write_time(b, bError);
    if (aError || bError) {
        return false;
    }
    return aTime == bTime && aSize == bSize && aSize != 0;
}

namespace {
// The one file name the NGX core looks for next to the executable (docs/D §6.17):
// whatever build the user picks is materialised under this name.
constexpr wchar_t const* kTargetModelName = L"nvngx_dlssnr.dll";
// The name a 310.8-class build is archived under. The docs and the panel have used
// it since the generation split; the selection reads it as "runtime path" without
// opening the file.
constexpr wchar_t const* kLegacyModelName = L"nvngx_dlssnr_310.8.dll";
constexpr wchar_t const* kRuntimeFolder   = L"nr-runtime";

// Sizes of the four NR builds measured on 2026-12-09 (docs/specs/nr.md "RTX 模型
// 选择"). NVIDIA calls every one of them nvngx_dlssnr.dll, so the name cannot say
// which generation it serves; the measured sizes can, without reading 266 MB.
constexpr unsigned long long kMainlineBytes = 266424944ull; // 310.9.16 (CL 39025366)
constexpr unsigned long long kLegacyBytes[] = {
    165840496ull, // 310.8 stock (CL 38718415) and TheosRP Standard
    165830144ull, // ShortFuse 310.8 (unsigned)
};

std::wstring lowerName(std::wstring text) {
    for (wchar_t& c : text) {
        c = static_cast<wchar_t>(::towlower(static_cast<wint_t>(c)));
    }
    return text;
}

bool hasLegacyMarker(std::wstring const& lower) {
    // The suffix older docs and the panel used before sizes were measured. Still the
    // fallback for builds whose size is not one of the four known ones.
    return lower.rfind(L"nvngx_dlssnr_310.8", 0) == 0 || lower.rfind(L"nvngx_dlssnr_int8", 0) == 0;
}
} // namespace

std::filesystem::path modDirectory(ll::mod::NativeMod& mod) {
    std::error_code             error;
    std::filesystem::path const absolute = std::filesystem::absolute(mod.getModDir(), error);
    return error ? mod.getModDir() : absolute;
}

std::filesystem::path nrRuntimeDirectory(ll::mod::NativeMod& mod) {
    return modDirectory(mod) / kRuntimeFolder;
}

NrModelKind nrModelKind(std::filesystem::path const& path) {
    std::error_code error;
    auto const      size = std::filesystem::file_size(path, error);
    if (!error) {
        if (size == kMainlineBytes) {
            return NrModelKind::Mainline;
        }
        for (auto const legacy : kLegacyBytes) {
            if (size == legacy) {
                return NrModelKind::Legacy;
            }
        }
    }

    std::wstring const name = lowerName(path.filename().wstring());
    if (name == kTargetModelName) {
        return NrModelKind::Mainline;
    }
    if (hasLegacyMarker(name)) {
        return NrModelKind::Legacy;
    }
    return NrModelKind::Other;
}

char const* nrModelKindName(NrModelKind kind) {
    switch (kind) {
    case NrModelKind::Mainline:
        return "mainline";
    case NrModelKind::Legacy:
        return "legacy";
    default:
        return "other";
    }
}

std::string nrModelArchiveName(std::filesystem::path const& path, NrModelKind kind) {
    switch (kind) {
    case NrModelKind::Mainline:
        return toUtf8(kTargetModelName);
    case NrModelKind::Legacy:
        return toUtf8(kLegacyModelName);
    default:
        return toUtf8(path.filename().wstring());
    }
}

unsigned long moveFile(std::filesystem::path const& source, std::filesystem::path const& target) {
    std::error_code error;
    std::filesystem::create_directories(target.parent_path(), error);
    if (::MoveFileExW(source.c_str(), target.c_str(), MOVEFILE_COPY_ALLOWED) != 0) {
        return 0;
    }
    return ::GetLastError();
}

std::filesystem::path uniqueFileIn(std::filesystem::path const& target) {
    std::error_code error;
    if (!std::filesystem::exists(target, error)) {
        return target;
    }
    std::filesystem::path const directory = target.parent_path();
    std::wstring const           stem      = target.stem().wstring();
    std::wstring const           extension = target.extension().wstring();
    for (int index = 2; index < 100; ++index) {
        std::filesystem::path const candidate = directory / (stem + L"_" + std::to_wstring(index) + extension);
        if (!std::filesystem::exists(candidate, error)) {
            return candidate;
        }
    }
    return {};
}

std::vector<std::string> listNrModelFiles() {
    std::vector<std::string> out;
    auto const               current = ll::mod::NativeMod::current();
    if (!current) {
        return out;
    }
    std::error_code error;
    for (auto const& entry : std::filesystem::directory_iterator(nrRuntimeDirectory(*current), error)) {
        if (error || !entry.is_regular_file(error)) {
            continue;
        }
        // The canonical name is the picker's "default" entry already; listing it twice
        // would just be a duplicate row. Everything else in the folder is a candidate:
        // the folder is ours, so a build the player renamed by hand still shows up.
        auto const name = entry.path().filename();
        if (entry.path().extension() != L".dll" || name == kTargetModelName) {
            continue;
        }
        out.push_back(toUtf8(name.wstring()));
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool ensureApplicationModel(std::filesystem::path const& source, bool replaceExisting) {
    std::wstring const appDir = applicationDirectory();
    if (appDir.empty()) {
        log::write(2, "nr.error.noExeDir"_tr());
        return false;
    }
    auto const target = applicationModelTarget();

    if (::GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (!replaceExisting) {
            ND_DEBUG("NR model already in place, skipping ({} , {})", target.string(), fileSizeText(target));
            return true;
        }
        // The user picked another build in the panel: the pick wins over whatever is
        // already materialised. If the file cannot be removed, the existing one stays
        // in use instead of failing the whole mod.
        if (!::DeleteFileW(target.c_str())) {
            log::write(1, "nr.warn.modelReplaceFailed"_tr(::GetLastError(), target.string()));
            return true;
        }
    }

    if (::GetFileAttributesW(source.c_str()) == INVALID_FILE_ATTRIBUTES) {
        log::write(2, "nr.error.modelMissing"_tr(source.string()));
        return false;
    }

    if (::CreateHardLinkW(target.c_str(), source.c_str(), nullptr)) {
        ND_DEBUG("NR model hard-linked next to the executable: {} -> {}", target.string(), source.string());
        return true;
    }
    DWORD const linkError = ::GetLastError();
    log::write(1, "nr.warn.hardlinkFailed"_tr(linkError, fileSizeText(source)));

    if (::CopyFileW(source.c_str(), target.c_str(), TRUE)) {
        log::write(0, "nr.info.modelCopied"_tr(target.string(), fileSizeText(target)));
        return true;
    }
    DWORD const copyError = ::GetLastError();
    log::write(
        2,
        "nr.error.modelUnwritable"_tr(target.string(), linkError, copyError, source.string())
    );
    return false;
}

} // namespace neurodragon::utils
