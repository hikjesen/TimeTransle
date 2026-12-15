#pragma once

#include <Windows.h>
#include <MinHook.h>

#include <bit>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <initializer_list>
#include <string_view>

namespace timetransle::hook {

inline bool is_windows_path(std::wstring_view path) {
    wchar_t windows[MAX_PATH]{};
    const UINT prefix = GetWindowsDirectoryW(windows, MAX_PATH);
    return prefix && prefix < MAX_PATH && path.size() > prefix &&
           _wcsnicmp(path.data(), windows, prefix) == 0 &&
           (path[prefix] == L'\\' || windows[prefix - 1] == L'\\');
}

inline bool is_non_windows_module(HMODULE module) {
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    return length && length < MAX_PATH && !is_windows_path({path, length});
}

template<class Fn>
bool install_hook(void* target, Fn detour, Fn& original) {
    if (original) return true;
    if (!target || MH_CreateHook(target, std::bit_cast<void*>(detour),
                                 reinterpret_cast<void**>(&original)) != MH_OK) return false;
    if (MH_EnableHook(target) == MH_OK) return true;
    MH_RemoveHook(target);
    original = nullptr;
    return false;
}

template<class Fn>
bool install_non_windows_hook(void* target, Fn detour, Fn& original) {
    if (original) return true;
    HMODULE owner{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                            reinterpret_cast<LPCWSTR>(target), &owner)) return false;
    // Keep the code behind every active trampoline loaded for its lifetime.
    if (is_non_windows_module(owner) && install_hook(target, detour, original)) return true;
    FreeLibrary(owner);
    return false;
}

struct ImportPatch {
    const char* name;
    void* replacement;
    void** original;

    template<class Fn>
    ImportPatch(const char* symbol, Fn detour, Fn* saved = nullptr)
        : name(symbol), replacement(std::bit_cast<void*>(detour)), original(reinterpret_cast<void**>(saved)) {}
};

inline std::size_t patch_imports(HMODULE module, const char* library, std::initializer_list<ImportPatch> patches) {
    auto* base = reinterpret_cast<std::byte*>(module);
    auto* dos = reinterpret_cast<PIMAGE_DOS_HEADER>(base);
    auto* headers = reinterpret_cast<PIMAGE_NT_HEADERS>(base + dos->e_lfanew);
    const auto& directory = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!directory.VirtualAddress) return 0;
    std::size_t patched = 0;
    auto* descriptor = reinterpret_cast<PIMAGE_IMPORT_DESCRIPTOR>(base + directory.VirtualAddress);
    for (; descriptor->Name; ++descriptor) {
        if (!descriptor->OriginalFirstThunk ||
            _stricmp(reinterpret_cast<const char*>(base + descriptor->Name), library) != 0) continue;
        auto* names = reinterpret_cast<PIMAGE_THUNK_DATA>(base + descriptor->OriginalFirstThunk);
        auto* imports = reinterpret_cast<PIMAGE_THUNK_DATA>(base + descriptor->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++imports) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            auto* entry = reinterpret_cast<PIMAGE_IMPORT_BY_NAME>(base + names->u1.AddressOfData);
            auto** slot = reinterpret_cast<void**>(&imports->u1.Function);
            for (const auto& patch : patches) {
                if (std::strcmp(reinterpret_cast<const char*>(entry->Name), patch.name) != 0) continue;
                if (!patch.replacement) break;
                if (*slot == patch.replacement) {
                    ++patched;
                    break;
                }
                DWORD protection{};
                if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &protection)) {
                    if (patch.original && !*patch.original) *patch.original = *slot;
                    *slot = patch.replacement;
                    ++patched;
                    DWORD ignored{};
                    VirtualProtect(slot, sizeof(void*), protection, &ignored);
                }
                break;
            }
        }
    }
    return patched;
}

}  // namespace timetransle::hook
