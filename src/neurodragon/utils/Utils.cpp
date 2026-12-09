#include "neurodragon/utils/Utils.h"

#include "neurodragon/Log.h"
#include "neurodragon/Test.h"

#include "ll/api/i18n/I18n.h"

#include <algorithm>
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
} // namespace

std::vector<std::string> listNrModelFiles() {
    std::vector<std::string>    out;
    auto const                  current = ll::mod::NativeMod::current();
    if (!current) {
        return out;
    }
    std::error_code error;
    for (auto const& entry : std::filesystem::directory_iterator(current->getModDir(), error)) {
        if (error || !entry.is_regular_file(error)) {
            continue;
        }
        auto const name = entry.path().filename().wstring();
        if (name.rfind(L"nvngx_dlssnr", 0) != 0 || entry.path().extension() != L".dll") {
            continue;
        }
        // The canonical name is the picker's "default" entry already; listing it twice
        // would just be a duplicate row.
        if (name == kTargetModelName) {
            continue;
        }
        int const needed = ::WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string utf8(needed > 1 ? static_cast<std::size_t>(needed - 1) : 0, '\0');
        if (needed > 1) {
            ::WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, utf8.data(), needed, nullptr, nullptr);
        }
        out.push_back(std::move(utf8));
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool ensureApplicationModel(
    ll::mod::NativeMod&          mod,
    std::filesystem::path const& sourceName,
    bool                         replaceExisting
) {
    std::error_code             error;
    auto const                  modDir    = std::filesystem::absolute(mod.getModDir(), error);
    std::filesystem::path const directory = error ? mod.getModDir() : modDir;
    auto const                  source    = directory / sourceName;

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
