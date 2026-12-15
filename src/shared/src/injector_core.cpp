#include "timetransle/shared/injector_core.hpp"

#include <TlHelp32.h>

#include <algorithm>
#include <array>
#include <cwctype>
#include <optional>
#include <string>
#include <system_error>

#include "timetransle/shared/win_handle.hpp"

namespace timetransle {
namespace {

class LocalLibrary final {
public:
    explicit LocalLibrary(const HMODULE module = nullptr) noexcept
        : module_(module) {}
    ~LocalLibrary() {
        if (module_ != nullptr) {
            FreeLibrary(module_);
        }
    }

    LocalLibrary(const LocalLibrary&) = delete;
    LocalLibrary& operator=(const LocalLibrary&) = delete;

    [[nodiscard]] HMODULE get() const noexcept { return module_; }

private:
    HMODULE module_{};
};

class RemoteBuffer final {
public:
    RemoteBuffer(const HANDLE process, const std::size_t bytes) noexcept
        : process_(process),
          address_(VirtualAllocEx(
              process,
              nullptr,
              bytes,
              MEM_COMMIT | MEM_RESERVE,
              PAGE_READWRITE)) {}

    ~RemoteBuffer() {
        if (address_ != nullptr) {
            VirtualFreeEx(process_, address_, 0, MEM_RELEASE);
        }
    }

    RemoteBuffer(const RemoteBuffer&) = delete;
    RemoteBuffer& operator=(const RemoteBuffer&) = delete;

    [[nodiscard]] void* get() const noexcept { return address_; }
    void release() noexcept { address_ = nullptr; }

private:
    HANDLE process_{};
    void* address_{};
};

[[nodiscard]] std::wstring to_lower(std::wstring text) {
    for (auto& ch : text) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return text;
}

[[nodiscard]] std::optional<std::uintptr_t> find_remote_module(
    const std::uint32_t pid,
    const std::wstring_view module_name) {
    UniqueHandle snapshot;
    for (int attempt = 0; attempt < 25; ++attempt) {
        snapshot.reset(CreateToolhelp32Snapshot(
            TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32,
            pid));
        if (snapshot.valid()) break;
        const DWORD err = GetLastError();
        if (err != ERROR_BAD_LENGTH && err != ERROR_PARTIAL_COPY) {
            return std::nullopt;
        }
        Sleep(5);
    }
    if (!snapshot.valid()) {
        return std::nullopt;
    }

    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Module32FirstW(snapshot.get(), &entry) == FALSE) {
        return std::nullopt;
    }

    const auto expected = to_lower(std::wstring{module_name});
    do {
        if (to_lower(entry.szModule) == expected) {
            return reinterpret_cast<std::uintptr_t>(entry.modBaseAddr);
        }
    } while (Module32NextW(snapshot.get(), &entry) != FALSE);
    return std::nullopt;
}

[[nodiscard]] bool write_remote_bytes(
    const HANDLE process,
    void* const dst,
    const void* const src,
    const std::size_t bytes) noexcept {
    SIZE_T written{};
    return WriteProcessMemory(process, dst, src, bytes, &written) != FALSE &&
           written == bytes;
}

}  // namespace

ErrorCode inject_hook_dll(
    const std::uint32_t pid,
    const std::filesystem::path& hook_dll_path,
    const std::wstring_view pipe_name) {
    if (pid == 0 || pipe_name.empty() || pipe_name.size() >= 128) {
        return ErrorCode::invalid_argument;
    }

    std::error_code fs_err;
    if (!std::filesystem::is_regular_file(hook_dll_path, fs_err) || fs_err) {
        return ErrorCode::dll_not_found;
    }

    // Resolve TimeTransleInitializeThread RVA without executing DllMain.
    LocalLibrary local_hook{LoadLibraryExW(
        hook_dll_path.c_str(),
        nullptr,
        DONT_RESOLVE_DLL_REFERENCES)};
    if (local_hook.get() == nullptr) {
        return ErrorCode::dll_load_failed;
    }
    const auto local_init = GetProcAddress(
        local_hook.get(),
        "TimeTransleInitializeThread");
    if (local_init == nullptr) {
        return ErrorCode::hook_init_failed;
    }
    const auto init_offset =
        reinterpret_cast<std::uintptr_t>(local_init) -
        reinterpret_cast<std::uintptr_t>(local_hook.get());

    UniqueHandle process{OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
            PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ |
            SYNCHRONIZE,
        FALSE,
        pid)};
    if (!process.valid()) {
        return ErrorCode::access_denied;
    }

    const auto dll_filename = hook_dll_path.filename().wstring();
    auto remote_base = find_remote_module(pid, dll_filename);

    if (!remote_base.has_value()) {
        const auto full_path = hook_dll_path.wstring();
        const auto path_bytes = (full_path.size() + 1U) * sizeof(wchar_t);
        RemoteBuffer remote_path{process.get(), path_bytes};
        if (remote_path.get() == nullptr ||
            !write_remote_bytes(
                process.get(),
                remote_path.get(),
                full_path.c_str(),
                path_bytes)) {
            return ErrorCode::dll_load_failed;
        }

        const auto local_kernel32 = GetModuleHandleW(L"kernel32.dll");
        const auto local_load_lib =
            local_kernel32 == nullptr
                ? nullptr
                : GetProcAddress(local_kernel32, "LoadLibraryW");
        auto remote_kernel32 = find_remote_module(pid, L"kernel32.dll");
        if (!remote_kernel32.has_value() && local_kernel32 != nullptr) {
            // Fresh CREATE_SUSPENDED processes have not initialized PEB.Ldr yet.
            // kernel32.dll is a KnownDLL mapped at the identical base in same-arch processes.
            remote_kernel32 = reinterpret_cast<std::uintptr_t>(local_kernel32);
        }
        if (local_load_lib == nullptr || !remote_kernel32.has_value()) {
            return ErrorCode::dll_load_failed;
        }
        const auto remote_load_lib =
            *remote_kernel32 +
            (reinterpret_cast<std::uintptr_t>(local_load_lib) -
             reinterpret_cast<std::uintptr_t>(local_kernel32));

        UniqueHandle load_thread{CreateRemoteThread(
            process.get(),
            nullptr,
            0,
            reinterpret_cast<LPTHREAD_START_ROUTINE>(remote_load_lib),
            remote_path.get(),
            0,
            nullptr)};
        if (!load_thread.valid()) {
            return ErrorCode::dll_load_failed;
        }
        if (WaitForSingleObject(load_thread.get(), 10'000) != WAIT_OBJECT_0) {
            remote_path.release();
            return ErrorCode::timeout;
        }

        remote_base = find_remote_module(pid, dll_filename);
        if (!remote_base.has_value()) {
            return ErrorCode::dll_load_failed;
        }
    }

    HookBootstrap bootstrap{};
    bootstrap.process_id = pid;
    std::copy(pipe_name.begin(), pipe_name.end(), bootstrap.pipe_name);
    bootstrap.pipe_name[pipe_name.size()] = L'\0';

    RemoteBuffer remote_bootstrap{process.get(), sizeof(bootstrap)};
    if (remote_bootstrap.get() == nullptr ||
        !write_remote_bytes(
            process.get(),
            remote_bootstrap.get(),
            &bootstrap,
            sizeof(bootstrap))) {
        return ErrorCode::hook_init_failed;
    }

    const auto remote_init = *remote_base + init_offset;
    UniqueHandle init_thread{CreateRemoteThread(
        process.get(),
        nullptr,
        0,
        reinterpret_cast<LPTHREAD_START_ROUTINE>(remote_init),
        remote_bootstrap.get(),
        0,
        nullptr)};
    if (!init_thread.valid()) {
        return ErrorCode::hook_init_failed;
    }

    if (WaitForSingleObject(init_thread.get(), 10'000) != WAIT_OBJECT_0) {
        remote_bootstrap.release();
        return ErrorCode::timeout;
    }

    DWORD exit_code{};
    if (GetExitCodeThread(init_thread.get(), &exit_code) == FALSE) {
        return ErrorCode::hook_init_failed;
    }
    return static_cast<ErrorCode>(exit_code);
}

}  // namespace timetransle
