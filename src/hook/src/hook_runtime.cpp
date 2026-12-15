#include "savestate_hooks.hpp"
#include "module_imports.hpp"
#include "timetransle/hook/unity_adapter.hpp"
#include "timetransle/shared/virtual_clock.hpp"
#include "timetransle/shared/win_handle.hpp"

#include <MinHook.h>
#include <mmsystem.h>
#include <winternl.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <iterator>
#include <mutex>
#include <optional>
#include <span>

namespace timetransle::hook {
namespace {

decltype(&QueryPerformanceCounter) original_qpc{};
decltype(&GetTickCount) original_tick32{};
decltype(&GetTickCount64) original_tick64{};
decltype(&timeGetTime) original_time_get_time{};
decltype(&GetSystemTimeAsFileTime) original_file_time{}, original_precise_time{};
decltype(&Sleep) original_sleep{};
decltype(&SleepEx) original_sleep_ex{};
using LdrLoadDllFn = NTSTATUS (NTAPI*)(PWCHAR, PULONG, PUNICODE_STRING, PHANDLE);
LdrLoadDllFn original_ldr_load_dll{};
UnityTimeGetter original_get_ts{}, original_get_dt{};
UnityTimeSetter original_set_ts{};
UnityAdapter unity;
std::optional<VirtualClock> clock_storage;
std::optional<VirtualClock> audio_clock_storage;
SRWLOCK game_clock_lock = SRWLOCK_INIT;
bool game_user_paused = false;
bool game_barrier_frozen = false;
SRWLOCK audio_clock_lock = SRWLOCK_INIT;
bool audio_user_paused = false;
bool audio_barrier_frozen = false;
std::atomic<bool> audio_restoring{};
std::atomic<VirtualClock*> clock_ptr{};
std::uint64_t frequency{};
std::atomic<bool> sleep_scaling_enabled{}, ipc_active{};
std::mutex init_mutex;
HookBootstrap bootstrap{};

std::int64_t real_qpc(void*) noexcept {
    LARGE_INTEGER counter{};
    original_qpc(&counter);
    return counter.QuadPart;
}

void restore_audio_locked() noexcept {
    // Another mixer reader must not pass between clearing the flag and updating the anchor.
    audio_restoring.store(true);
    std::int64_t qpc{};
    if (savestate::consume_pending_audio_restore(qpc)) audio_clock_storage->restore_virtual_qpc(qpc);
    audio_restoring.store(false);
}

std::int64_t read_audio_qpc() noexcept {
    if (savestate::has_pending_audio_restore() || audio_restoring.load()) {
        AcquireSRWLockExclusive(&audio_clock_lock);
        restore_audio_locked();
        ReleaseSRWLockExclusive(&audio_clock_lock);
    }
    return audio_clock_storage->read_qpc();
}

void set_barrier_frozen(bool frozen) noexcept {
    AcquireSRWLockExclusive(&game_clock_lock);
    game_barrier_frozen = frozen;
    clock_storage->set_paused(game_user_paused || game_barrier_frozen);
    AcquireSRWLockExclusive(&audio_clock_lock);
    if (!frozen) restore_audio_locked();
    audio_barrier_frozen = frozen;
    audio_clock_storage->set_paused(audio_user_paused || audio_barrier_frozen);
    ReleaseSRWLockExclusive(&audio_clock_lock);
    ReleaseSRWLockExclusive(&game_clock_lock);
}

extern "C" long long __cdecl audio_perf_counter() noexcept {
    return read_audio_qpc();
}

BOOL WINAPI audio_qpc(LARGE_INTEGER* value) {
    if (!value) return original_qpc(value);
    value->QuadPart = read_audio_qpc();
    return TRUE;
}

DWORD sleep_chunk(DWORD ms, BOOL alertable) {
    savestate::maybe_park_if_requested();
    const DWORD result = original_sleep_ex(ms, alertable);
    savestate::maybe_park_if_requested();
    return result;
}

DWORD WINAPI audio_sleep_ex(DWORD ms, BOOL alertable) {
    if (!savestate::is_rollback_thread()) return original_sleep_ex(ms, alertable);
    do {
        const DWORD slice = std::min(ms, 16UL);
        const DWORD result = sleep_chunk(slice, alertable);
        if (result == WAIT_IO_COMPLETION) return result;
        if (ms != INFINITE) ms -= slice;
    } while (ms);
    return 0;
}

void WINAPI audio_sleep(DWORD ms) {
    if (savestate::is_enabled()) audio_sleep_ex(ms, FALSE);
    else original_sleep(ms);
}

void patch_audio_modules() {
    // Also check dependencies loaded implicitly. Hold a reference only for the IAT walk.
    for (const auto name : {L"dsound.dll", L"dsoal-aldrv.dll"}) {
        HMODULE module{};
        if (!GetModuleHandleExW(0, name, &module)) continue;
        if (is_non_windows_module(module)) {
            static SRWLOCK patch_lock = SRWLOCK_INIT;
            AcquireSRWLockExclusive(&patch_lock);
            patch_imports(module, "MSVCP140.dll", {{"_Query_perf_counter", audio_perf_counter}});
            patch_imports(module, "KERNEL32.dll", {
                {"QueryPerformanceCounter", audio_qpc},
                {"Sleep", audio_sleep},
                {"SleepEx", audio_sleep_ex},
                {"GetSystemTimeAsFileTime", original_file_time},
                {"GetSystemTimePreciseAsFileTime", original_precise_time},
            });
            ReleaseSRWLockExclusive(&patch_lock);
        }
        FreeLibrary(module);
    }
}

NTSTATUS NTAPI hooked_ldr_load_dll(PWCHAR path, PULONG flags, PUNICODE_STRING name, PHANDLE handle) {
    const NTSTATUS status = original_ldr_load_dll(path, flags, name, handle);
    if (status >= 0) {
        const auto error = GetLastError();
        patch_audio_modules();
        if (savestate::is_enabled()) savestate::on_dll_loaded();
        SetLastError(error);
    }
    return status;
}

VirtualClock* win32_clock() noexcept {
    return unity.is_active() ? nullptr : clock_ptr.load();
}

BOOL WINAPI hooked_qpc(LARGE_INTEGER* value) {
    auto* clock = win32_clock();
    if (!clock || !value) return original_qpc(value);
    value->QuadPart = clock->read_qpc();
    return TRUE;
}

DWORD WINAPI hooked_tick32() {
    auto* clock = win32_clock();
    return clock ? clock->read_tick32() : original_tick32();
}

ULONGLONG WINAPI hooked_tick64() {
    auto* clock = win32_clock();
    return clock ? clock->read_tick64() : original_tick64();
}

DWORD WINAPI hooked_time_get_time() {
    auto* clock = win32_clock();
    return clock ? clock->read_time_get_time() : original_time_get_time();
}

void read_file_time(FILETIME* out, decltype(original_file_time) original) {
    auto* clock = win32_clock();
    if (!clock || !out) return original(out);
    const auto value = clock->read_file_time_100ns();
    *out = {static_cast<DWORD>(value), static_cast<DWORD>(value >> 32)};
}

void WINAPI hooked_file_time(FILETIME* out) { read_file_time(out, original_file_time); }
void WINAPI hooked_precise_time(FILETIME* out) { read_file_time(out, original_precise_time); }

VirtualClock* sleep_clock(DWORD ms) noexcept {
    if (!sleep_scaling_enabled.load(std::memory_order_relaxed) || ms == 0 || ms == INFINITE)
        return nullptr;
    return win32_clock();
}

DWORD scaled_sleep(VirtualClock& clock, DWORD ms, BOOL alertable) {
    // read_qpc integrates the original QPC at each speed transition, including mid-chunk changes.
    const auto initial_epoch = clock.state().step_epoch;
    const auto start = clock.read_qpc();
    const bool cooperative = savestate::is_rollback_thread();
    while (sleep_scaling_enabled.load(std::memory_order_relaxed) && ipc_active.load()) {
        const auto state = clock.state();
        if (state.step_epoch != initial_epoch) break;
        const double elapsed_ms = static_cast<double>(clock.read_qpc() - start) * 1000.0 /
                                  static_cast<double>(frequency);
        const double remaining = static_cast<double>(ms) - elapsed_ms;
        if (remaining <= 0) break;
        const double real_wait = remaining / state.speed;
        const DWORD chunk = state.paused ? 10U
            : (real_wait < 0.5 ? 0U : static_cast<DWORD>(std::clamp(std::ceil(real_wait), 1.0, cooperative ? 16.0 : 25.0)));
        const DWORD result = cooperative ? sleep_chunk(chunk, alertable) : original_sleep_ex(chunk, alertable);
        if (result == WAIT_IO_COMPLETION) return result;
        if (chunk == 0U) break;
    }
    return 0;
}

void WINAPI hooked_sleep(DWORD ms) {
    if (auto* clock = sleep_clock(ms)) {
        scaled_sleep(*clock, ms, FALSE);
    } else {
        audio_sleep(ms);
    }
}

DWORD WINAPI hooked_sleep_ex(DWORD ms, BOOL alertable) {
    auto* clock = sleep_clock(ms);
    return clock ? scaled_sleep(*clock, ms, alertable) : audio_sleep_ex(ms, alertable);
}

float __cdecl hooked_get_ts() {
    return unity.is_active() ? unity.get_time_scale() : original_get_ts();
}
void __cdecl hooked_set_ts(float value) {
    if (unity.is_active()) unity.set_time_scale(value);
    else original_set_ts(value);
}
float __cdecl hooked_get_dt() {
    return unity.is_active() ? unity.get_delta_time() : original_get_dt();
}

struct Hook {
    void* target;
    void* detour;
    void** original;
};

template<typename F>
Hook hook(void* target, F detour, F& original) {
    return {target, std::bit_cast<void*>(detour), reinterpret_cast<void**>(&original)};
}

bool prepare(std::span<const Hook> hooks) {
    size_t created = 0;
    for (const auto& entry : hooks) {
        if (MH_CreateHook(entry.target, entry.detour, entry.original) != MH_OK) break;
        ++created;
        if (MH_QueueEnableHook(entry.target) != MH_OK) break;
        if (created == hooks.size()) return true;
    }
    while (created) MH_RemoveHook(hooks[--created].target);
    return false;
}

void install_unity() {
    const auto found = discover_unity_runtime();
    if (found.runtime == TargetRuntime::generic) return;
    if (found.complete()) {
        const Hook hooks[] = {
            hook(found.get_time_scale, hooked_get_ts, original_get_ts),
            hook(found.set_time_scale, hooked_set_ts, original_set_ts),
            hook(found.get_delta_time, hooked_get_dt, original_get_dt)
        };
        if (prepare(hooks)) {
            if (MH_ApplyQueued() == MH_OK) {
                unity.activate(found.runtime, original_get_ts, original_set_ts, original_get_dt,
                               clock_storage->state().revision);
                return;
            }
            // Apply can partially succeed. Keep trampolines alive for calls already in flight.
            for (const auto& entry : hooks) MH_QueueDisableHook(entry.target);
            MH_ApplyQueued();
        }
    }
    unity.mark_degraded(found.runtime);
}

bool install_hooks() {
    if (clock_ptr.load()) return true;
    if (!clock_storage) {
        LARGE_INTEGER freq{}, start{};
        if (!QueryPerformanceFrequency(&freq) || !QueryPerformanceCounter(&start)) return false;
        frequency = static_cast<std::uint64_t>(freq.QuadPart);
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        ClockOrigins origins{start.QuadPart, frequency, GetTickCount64(), GetTickCount(),
                             timeGetTime(), std::bit_cast<std::uint64_t>(ft)};
        const auto initialized = MH_Initialize();
        if (initialized != MH_OK && initialized != MH_ERROR_ALREADY_INITIALIZED) return false;

        const auto kernel = GetModuleHandleW(L"kernel32.dll");
        const auto kernel_proc = [kernel](const char* name) {
            return std::bit_cast<void*>(GetProcAddress(kernel, name));
        };
        const Hook hooks[] = {
            hook(kernel_proc("QueryPerformanceCounter"), hooked_qpc, original_qpc),
            hook(kernel_proc("GetTickCount"), hooked_tick32, original_tick32),
            hook(kernel_proc("GetTickCount64"), hooked_tick64, original_tick64),
            hook(std::bit_cast<void*>(GetProcAddress(GetModuleHandleW(L"winmm.dll"), "timeGetTime")),
                 hooked_time_get_time, original_time_get_time),
            hook(kernel_proc("GetSystemTimeAsFileTime"), hooked_file_time, original_file_time),
            hook(kernel_proc("Sleep"), hooked_sleep, original_sleep),
            hook(kernel_proc("SleepEx"), hooked_sleep_ex, original_sleep_ex),
            hook(std::bit_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrLoadDll")),
                 hooked_ldr_load_dll, original_ldr_load_dll),
            hook(kernel_proc("GetSystemTimePreciseAsFileTime"), hooked_precise_time, original_precise_time)
        };
        const std::span all(hooks);
        if (!prepare(all.first(all.size() - (all.back().target == nullptr ? 1U : 0U)))) return false;
        AcquireSRWLockExclusive(&game_clock_lock);
        clock_storage.emplace(origins, real_qpc);
        ReleaseSRWLockExclusive(&game_clock_lock);
        AcquireSRWLockExclusive(&audio_clock_lock);
        audio_clock_storage.emplace(origins, real_qpc);
        ReleaseSRWLockExclusive(&audio_clock_lock);
    }
    // Retain prepared trampolines on a partial apply so a later attach can retry.
    if (MH_ApplyQueued() != MH_OK) return false;
    patch_audio_modules();
    install_unity();
    clock_ptr.store(&*clock_storage);
    return true;
}

void reset_clock_session() {
    sleep_scaling_enabled.store(false);
    AcquireSRWLockExclusive(&game_clock_lock);
    game_user_paused = false;
    game_barrier_frozen = false;
    clock_storage->reset();
    AcquireSRWLockExclusive(&audio_clock_lock);
    audio_user_paused = false;
    audio_barrier_frozen = false;
    audio_clock_storage->reset();
    ReleaseSRWLockExclusive(&audio_clock_lock);
    ReleaseSRWLockExclusive(&game_clock_lock);
    unity.reset_to_normal(clock_storage->state().revision);
}

void reset_session() {
    reset_clock_session();
    savestate::disable();
}

StatusPacket execute(const CommandPacket& cmd) {
    auto& clock = *clock_storage;
    bool ok = cmd.magic == ipc_magic;
    if (ok) {
        switch (cmd.op) {
            case CommandOp::get_status: break;
            case CommandOp::enable_savestate:
                ok = savestate::enable(original_sleep, original_tick64, set_barrier_frozen);
                break;
            case CommandOp::restore_virtual_qpc:
                AcquireSRWLockExclusive(&game_clock_lock);
                ok = clock.restore_virtual_qpc(cmd.int_value);
                ReleaseSRWLockExclusive(&game_clock_lock);
                AcquireSRWLockExclusive(&audio_clock_lock);
                restore_audio_locked();
                ReleaseSRWLockExclusive(&audio_clock_lock);
                break;
            case CommandOp::set_speed:
            case CommandOp::set_paused: {
                AcquireSRWLockExclusive(&game_clock_lock);
                ok = cmd.op == CommandOp::set_speed ? clock.set_speed(cmd.value) :
                     (cmd.flag <= 1 && clock.set_paused(cmd.flag != 0 || game_barrier_frozen));
                if (ok && cmd.op == CommandOp::set_paused) {
                    game_user_paused = cmd.flag != 0;
                    AcquireSRWLockExclusive(&audio_clock_lock);
                    audio_user_paused = game_user_paused;
                    audio_clock_storage->set_paused(audio_user_paused || audio_barrier_frozen);
                    ReleaseSRWLockExclusive(&audio_clock_lock);
                }
                const auto state = clock.state();
                const bool paused = game_user_paused;
                ReleaseSRWLockExclusive(&game_clock_lock);
                if (ok) unity.queue_state(state.speed, paused, state.revision);
                break;
            }
            case CommandOp::step_ms:
                AcquireSRWLockExclusive(&game_clock_lock);
                ok = clock.step_ms(cmd.value);
                ReleaseSRWLockExclusive(&game_clock_lock);
                if (ok) unity.request_step(clock.state().revision);
                break;
            case CommandOp::set_sleep_scaling:
                ok = cmd.flag <= 1;
                if (ok) sleep_scaling_enabled.store(cmd.flag != 0);
                break;
            case CommandOp::reset:
                reset_clock_session();
                break;
            case CommandOp::shutdown:
                reset_session();
                break;
            default: ok = false; break;
        }
    }
    const auto state = clock.state();
    StatusPacket status{};
    status.error = ok ? ErrorCode::ok : ErrorCode::invalid_argument;
    if (!ok && cmd.magic == ipc_magic && cmd.op == CommandOp::enable_savestate)
        status.error = ErrorCode::savestate_unavailable;
    status.speed = state.speed;
    AcquireSRWLockShared(&game_clock_lock);
    status.paused = game_user_paused;
    ReleaseSRWLockShared(&game_clock_lock);
    status.sleep_scaling = sleep_scaling_enabled.load();
    status.revision = state.revision;
    status.virtual_qpc = clock.read_qpc();
    status.audio_virtual_qpc = read_audio_qpc();
    status.cs_list_rva = savestate::cs_list_rva();
    status.savestate_enabled = savestate::is_enabled() ? 1U : 0U;
    status.savestate_ready = savestate::is_ready() ? 1U : 0U;
    status.health_flags = savestate::health_flags();
    status.sys_heap_peak_bytes = savestate::sys_heap_peak_bytes();
    unity.fill_status(status);
    return status;
}

UniqueHandle connect_pipe(const wchar_t* name) {
    const auto end = original_tick64() + 5000;
    for (;;) {
        UniqueHandle pipe(CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                      OPEN_EXISTING, 0, nullptr));
        if (pipe.valid()) return pipe;
        const DWORD error = GetLastError();
        const auto now = original_tick64();
        if (now >= end) break;
        const auto remaining = static_cast<DWORD>(end - now);
        if (error == ERROR_PIPE_BUSY) {
            if (!WaitNamedPipeW(name, remaining) && GetLastError() != ERROR_FILE_NOT_FOUND) break;
        } else if (error == ERROR_FILE_NOT_FOUND) {
            original_sleep(std::min(remaining, 10UL));
        } else {
            break;
        }
    }
    return UniqueHandle{};
}

DWORD WINAPI ipc_thread(void*) {
    auto pipe = connect_pipe(bootstrap.pipe_name);
    CommandPacket cmd{};
    bool shutdown = false;
    while (pipe.valid() && pipe_read_exact(pipe.get(), &cmd, sizeof(cmd))) {
        const auto reply = execute(cmd);
        shutdown = reply.error == ErrorCode::ok && cmd.op == CommandOp::shutdown;
        if (!pipe_write_exact(pipe.get(), &reply, sizeof(reply)) || shutdown) break;
    }
    if (!shutdown) reset_session();
    pipe.reset();
    ipc_active.store(false);
    return 0;
}

ErrorCode initialize(const HookBootstrap* input) {
    if (!input || input->magic != ipc_magic || input->process_id != GetCurrentProcessId() ||
        !input->pipe_name[0] || std::find(std::begin(input->pipe_name), std::end(input->pipe_name),
                                         L'\0') == std::end(input->pipe_name)) return ErrorCode::invalid_argument;
    std::lock_guard lock(init_mutex);
    if (ipc_active.load()) return ErrorCode::already_attached;
    if (!install_hooks()) return ErrorCode::hook_init_failed;
    reset_session();
    bootstrap = *input;
    ipc_active.store(true);
    UniqueHandle thread(CreateThread(nullptr, 0, ipc_thread, nullptr, 0, nullptr));
    if (thread.valid()) return ErrorCode::ok;
    ipc_active.store(false);
    return ErrorCode::internal_error;
}

}  // namespace
}  // namespace timetransle::hook

extern "C" __declspec(dllexport) DWORD WINAPI TimeTransleInitializeThread(void* raw_bootstrap) noexcept {
    return static_cast<DWORD>(timetransle::hook::initialize(
        static_cast<const timetransle::HookBootstrap*>(raw_bootstrap)));
}
