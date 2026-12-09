#include "neurodragon/nr/NrModulePathHook.h"

#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace neurodragon::nr {
namespace {

std::mutex   gMutex;
HMODULE      gFeatureModule = nullptr;
std::wstring gPathW;
std::string  gPathA;
std::vector<void**> gSlots;
std::vector<void*>  gOriginals;
unsigned     gRewrites = 0;

std::string toAnsi(std::wstring const& text) {
    if (text.empty()) {
        return {};
    }
    int const required = ::WideCharToMultiByte(CP_ACP, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (required <= 1) {
        return {};
    }
    std::string result(static_cast<std::size_t>(required), '\0');
    if (::WideCharToMultiByte(CP_ACP, 0, text.c_str(), -1, result.data(), required, nullptr, nullptr) <= 0) {
        return {};
    }
    result.pop_back();
    return result;
}

template <class Char>
DWORD copyPath(std::basic_string<Char> const& path, Char* destination, DWORD capacity) {
    if (!destination || capacity == 0 || path.empty()) {
        return 0;
    }
    if (path.size() >= capacity) {
        std::size_t const copied = static_cast<std::size_t>(capacity - 1);
        std::memcpy(destination, path.data(), copied * sizeof(Char));
        destination[copied] = Char{};
        ::SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return capacity;
    }
    std::memcpy(destination, path.data(), path.size() * sizeof(Char));
    destination[path.size()] = Char{};
    return static_cast<DWORD>(path.size());
}

DWORD WINAPI hookGetModuleFileNameW(HMODULE module, LPWSTR filename, DWORD capacity) {
    DWORD const original = ::GetModuleFileNameW(module, filename, capacity);
    if (!module || !filename || capacity == 0) {
        return original;
    }
    std::scoped_lock lock(gMutex);
    if (module == gFeatureModule) {
        return original; // the runtime asking about itself stays truthful
    }
    ++gRewrites;
    return copyPath(gPathW, filename, capacity);
}

DWORD WINAPI hookGetModuleFileNameA(HMODULE module, LPSTR filename, DWORD capacity) {
    DWORD const original = ::GetModuleFileNameA(module, filename, capacity);
    if (!module || !filename || capacity == 0) {
        return original;
    }
    std::scoped_lock lock(gMutex);
    if (module == gFeatureModule) {
        return original;
    }
    ++gRewrites;
    return copyPath(gPathA, filename, capacity);
}

bool patchSlot(void** slot, void* replacement, void** original) {
    if (!slot || !replacement || !original) {
        return false;
    }
    DWORD oldProtection = 0;
    if (!::VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &oldProtection)) {
        return false;
    }
    *original = ::InterlockedExchangePointer(slot, replacement);
    DWORD ignored = 0;
    ::VirtualProtect(slot, sizeof(*slot), oldProtection, &ignored);
    return true;
}

bool matches(char const* name, void** replacement) {
    if (std::strcmp(name, "GetModuleFileNameW") == 0) {
        *replacement = reinterpret_cast<void*>(&hookGetModuleFileNameW);
        return true;
    }
    if (std::strcmp(name, "GetModuleFileNameA") == 0) {
        *replacement = reinterpret_cast<void*>(&hookGetModuleFileNameA);
        return true;
    }
    return false;
}

// Walks the module's import directory and rewrites every GetModuleFileNameW/A
// slot. Called with gMutex held.
void patchImportsLocked(HMODULE module) {
    auto* base = reinterpret_cast<unsigned char*>(module);
    auto* dos  = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        return;
    }
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return;
    }
    auto const& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (directory.VirtualAddress == 0 || directory.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        return;
    }
    for (auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress);
         descriptor->Name != 0;
         ++descriptor) {
        if (descriptor->OriginalFirstThunk == 0) {
            continue;
        }
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + descriptor->OriginalFirstThunk);
        auto* iat   = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + descriptor->FirstThunk);
        for (; names->u1.AddressOfData != 0 && iat->u1.Function != 0; ++names, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) {
                continue;
            }
            auto* import = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            void* replacement = nullptr;
            if (!matches(reinterpret_cast<char const*>(import->Name), &replacement)) {
                continue;
            }
            void* original = nullptr;
            if (patchSlot(reinterpret_cast<void**>(&iat->u1.Function), replacement, &original)) {
                gSlots.push_back(reinterpret_cast<void**>(&iat->u1.Function));
                gOriginals.push_back(original);
            }
        }
    }
}

// Called with gMutex held.
void restoreLocked() {
    for (std::size_t index = gSlots.size(); index > 0; --index) {
        void** slot = gSlots[index - 1];
        DWORD  oldProtection = 0;
        if (!slot || !::VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &oldProtection)) {
            continue;
        }
        ::InterlockedExchangePointer(slot, gOriginals[index - 1]);
        DWORD ignored = 0;
        ::VirtualProtect(slot, sizeof(*slot), oldProtection, &ignored);
    }
    gSlots.clear();
    gOriginals.clear();
    gFeatureModule = nullptr;
    gPathW.clear();
    gPathA.clear();
}

} // namespace

unsigned installModulePathHook(HMODULE featureModule, std::wstring const& normalLoaderPath) {
    if (!featureModule || normalLoaderPath.empty()) {
        return 0;
    }
    std::scoped_lock lock(gMutex);
    if (gFeatureModule == featureModule && gPathW == normalLoaderPath) {
        return static_cast<unsigned>(gSlots.size()); // already installed for this pair
    }
    if (gFeatureModule) {
        restoreLocked();
    }
    gFeatureModule = featureModule;
    gPathW         = normalLoaderPath;
    gPathA         = toAnsi(normalLoaderPath);
    patchImportsLocked(featureModule);
    if (gSlots.empty()) {
        gFeatureModule = nullptr;
        gPathW.clear();
        gPathA.clear();
        return 0;
    }
    return static_cast<unsigned>(gSlots.size());
}

void restoreModulePathHook() {
    std::scoped_lock lock(gMutex);
    if (!gFeatureModule && gSlots.empty()) {
        return;
    }
    restoreLocked();
}

unsigned modulePathHookSlots() {
    std::scoped_lock lock(gMutex);
    return static_cast<unsigned>(gSlots.size());
}

unsigned modulePathHookRewrites() {
    std::scoped_lock lock(gMutex);
    return gRewrites;
}

} // namespace neurodragon::nr
