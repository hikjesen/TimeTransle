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
    savestate_busy,
    savestate_va_conflict,
    savestate_dib_changed,
    savestate_sys_heap_breached,
    savestate_foreign_audio,
    savestate_midi_active,
    savestate_pin_full,
    savestate_commit_failed,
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
        case ErrorCode::savestate_busy: return "SAVESTATE_BUSY";
        case ErrorCode::savestate_va_conflict: return "SAVESTATE_VA_CONFLICT";
        case ErrorCode::savestate_dib_changed: return "SAVESTATE_DIB_CHANGED";
        case ErrorCode::savestate_sys_heap_breached: return "SAVESTATE_SYS_HEAP_BREACHED";
        case ErrorCode::savestate_foreign_audio: return "SAVESTATE_FOREIGN_AUDIO";
        case ErrorCode::savestate_midi_active: return "SAVESTATE_MIDI_ACTIVE";
        case ErrorCode::savestate_pin_full: return "SAVESTATE_PIN_FULL";
        case ErrorCode::savestate_commit_failed: return "SAVESTATE_COMMIT_FAILED";
    }
    return "INTERNAL_ERROR";
}

enum HealthFlag : std::uint32_t {
    health_none = 0,
    health_sys_heap_breached = 1U << 0,
    health_alloc_track_overflow = 1U << 1,
    health_pin_table_full = 1U << 2,
    health_dib_changed = 1U << 3,
    health_foreign_audio_loaded = 1U << 4,
    health_midi_active = 1U << 5,
    health_audioses_loaded = 1U << 6,
};

enum class ThreadDomain : std::uint32_t {
    unknown = 0,
    rollback = 1,
    system = 2,
    tool = 3,
};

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
    std::uint32_t health_flags{};
    std::uint32_t reserved_status{};
    std::uint64_t sys_heap_peak_bytes{};
    std::int64_t audio_virtual_qpc{};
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

inline std::wstring barrier_park_wake_name(std::uint32_t pid) {
    return L"Local\\TimeTransle.BarrierParkWake." + std::to_wstring(pid);
}

inline std::wstring present_gate_go_name(std::uint32_t pid) {
    return L"Local\\TimeTransle.PresentGateGo." + std::to_wstring(pid);
}

inline std::wstring savestate_shared_name(std::uint32_t pid) {
    return L"Local\\TimeTransle.SavestateV2." + std::to_wstring(pid);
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
static_assert(sizeof(StatusPacket) == 112);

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
