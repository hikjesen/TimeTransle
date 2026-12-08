#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

namespace timetransle {

inline constexpr std::uint32_t ipc_magic = 0x324C5454U;  // "TTL2"
inline constexpr double minimum_speed = 0.05;
inline constexpr double initial_speed = 1.0;
inline constexpr double maximum_speed = 8.0;

enum class CommandOp : std::uint32_t {
    get_status = 1,
    set_speed = 2,
    set_paused = 3,
    step_ms = 4,
    set_sleep_scaling = 5,
    reset = 6,
    shutdown = 7,
    enable_savestate = 8,
    restore_virtual_qpc = 9,
};

enum class TargetRuntime : std::uint32_t {
    generic = 0,
    unity_mono = 1,
    unity_il2cpp = 2,
};

enum class EffectState : std::uint32_t {
    applied = 0,
    pending = 1,
    degraded = 2,
    failed = 3,
};

enum class ErrorCode : std::uint32_t {
    ok = 0,
    invalid_argument,
    access_denied,
    protected_process,
    critical_process,
    elevation_required,
    target_exited,
    architecture_unsupported,
    dll_not_found,
    dll_load_failed,
    hook_init_failed,
    pipe_disconnected,
    timeout,
    already_attached,
    internal_error,
    savestate_unavailable,
    savestate_failed,
    launch_failed,
    runtime_missing,
};

[[nodiscard]] inline std::string_view to_string(const ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::ok: return "OK";
        case ErrorCode::invalid_argument: return "INVALID_ARGUMENT";
        case ErrorCode::access_denied: return "ACCESS_DENIED";
        case ErrorCode::protected_process: return "PROTECTED_PROCESS";
        case ErrorCode::critical_process: return "CRITICAL_PROCESS";
        case ErrorCode::elevation_required: return "ELEVATION_REQUIRED";
        case ErrorCode::target_exited: return "TARGET_EXITED";
        case ErrorCode::architecture_unsupported: return "ARCH_UNSUPPORTED";
        case ErrorCode::dll_not_found: return "DLL_NOT_FOUND";
        case ErrorCode::dll_load_failed: return "DLL_LOAD_FAILED";
        case ErrorCode::hook_init_failed: return "HOOK_INIT_FAILED";
        case ErrorCode::pipe_disconnected: return "PIPE_DISCONNECTED";
        case ErrorCode::timeout: return "TIMEOUT";
        case ErrorCode::already_attached: return "ALREADY_ATTACHED";
        case ErrorCode::internal_error: return "INTERNAL_ERROR";
        case ErrorCode::savestate_unavailable: return "SAVESTATE_UNAVAILABLE";
        case ErrorCode::savestate_failed: return "SAVESTATE_FAILED";
        case ErrorCode::launch_failed: return "LAUNCH_FAILED";
        case ErrorCode::runtime_missing: return "RUNTIME_MISSING";
    }
    return "INTERNAL_ERROR";
}

struct CommandPacket {
    std::uint32_t magic{ipc_magic};
    CommandOp op{CommandOp::get_status};
    std::uint32_t flag{};
    std::uint32_t reserved{};
    double value{};
    std::int64_t int_value{};
};

struct StatusPacket {
    std::uint32_t magic{ipc_magic};
    ErrorCode error{ErrorCode::ok};
    double speed{initial_speed};
    std::uint32_t paused{};
    std::uint32_t sleep_scaling{};
    TargetRuntime runtime{TargetRuntime::generic};
    EffectState effect{EffectState::applied};
    std::uint64_t revision{};
    std::int64_t virtual_qpc{};
    std::uint64_t cs_list_rva{};
    std::uint32_t savestate_enabled{};
    std::uint32_t savestate_ready{};
    std::uint64_t sys_heap_base{};
    std::uint64_t sys_heap_size{};
    std::uint64_t cs_debug_slist_rva{};
};

inline constexpr std::size_t pinned_va_capacity = 16384;
struct PinnedVaTable {
    volatile LONG count;
    LONG reserved;
    std::uint64_t bases[pinned_va_capacity];
};

inline std::wstring barrier_req_name(std::uint32_t pid) {
    return L"Local\\TimeTransle.BarrierReq." + std::to_wstring(pid);
}

inline std::wstring barrier_parked_name(std::uint32_t pid) {
    return L"Local\\TimeTransle.BarrierParked." + std::to_wstring(pid);
}

inline std::wstring barrier_go_name(std::uint32_t pid) {
    return L"Local\\TimeTransle.BarrierGo." + std::to_wstring(pid);
}

inline std::wstring pinned_va_name(std::uint32_t pid) {
    return L"Local\\TimeTransle.PinnedVA." + std::to_wstring(pid);
}

struct HookBootstrap {
    std::uint32_t magic{ipc_magic};
    std::uint32_t process_id{};
    wchar_t pipe_name[128]{};
};

static_assert(std::is_trivially_copyable_v<CommandPacket>);
static_assert(std::is_trivially_copyable_v<StatusPacket>);
static_assert(std::is_trivially_copyable_v<HookBootstrap>);
static_assert(sizeof(CommandPacket) == 32);
static_assert(sizeof(StatusPacket) == 88);

[[nodiscard]] inline bool pipe_read_exact(
    const HANDLE pipe,
    void* const destination,
    const std::size_t bytes) noexcept {
    auto* out = static_cast<std::byte*>(destination);
    std::size_t done = 0;
    while (done < bytes) {
        DWORD read_now{};
        if (ReadFile(
                pipe,
                out + done,
                static_cast<DWORD>(bytes - done),
                &read_now,
                nullptr) == FALSE ||
            read_now == 0) {
            return false;
        }
        done += read_now;
    }
    return true;
}

[[nodiscard]] inline bool pipe_write_exact(
    const HANDLE pipe,
    const void* const source,
    const std::size_t bytes) noexcept {
    const auto* in = static_cast<const std::byte*>(source);
    std::size_t done = 0;
    while (done < bytes) {
        DWORD written{};
        if (WriteFile(
                pipe,
                in + done,
                static_cast<DWORD>(bytes - done),
                &written,
                nullptr) == FALSE ||
            written == 0) {
            return false;
        }
        done += written;
    }
    return true;
}

}  // namespace timetransle
