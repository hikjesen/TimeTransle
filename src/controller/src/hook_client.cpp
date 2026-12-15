#include "hook_client.hpp"
#include "timetransle/shared/injector_core.hpp"
#include "timetransle/shared/log.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <new>
#include <sddl.h>

namespace timetransle::controller {
namespace {
using namespace std::chrono_literals;
std::atomic_uint64_t next_pipe{};

UniqueHandle make_pipe(const std::wstring& name) {
    PSECURITY_DESCRIPTOR descriptor{};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;AU)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &descriptor, nullptr)) return UniqueHandle{};
    SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
    UniqueHandle pipe(CreateNamedPipeW(name.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, sizeof(CommandPacket), sizeof(StatusPacket), 0, &security));
    LocalFree(descriptor);
    return pipe;
}

// Drain cancelled I/O before its OVERLAPPED or buffer goes out of scope.
ErrorCode finish_io(HANDLE pipe, OVERLAPPED& io, HANDLE cancel, DWORD& bytes) {
    HANDLE events[]{cancel, io.hEvent};
    const auto wait = WaitForMultipleObjects(2, events, FALSE, 5000);
    if (wait != WAIT_OBJECT_0 + 1) {
        CancelIoEx(pipe, &io);
        GetOverlappedResult(pipe, &io, &bytes, TRUE);
        return wait == WAIT_TIMEOUT ? ErrorCode::timeout : ErrorCode::pipe_disconnected;
    }
    return GetOverlappedResult(pipe, &io, &bytes, FALSE) ? ErrorCode::ok : ErrorCode::pipe_disconnected;
}

ErrorCode connect_pipe(HANDLE pipe, HANDLE event, HANDLE cancel) {
    OVERLAPPED io{};
    io.hEvent = event;
    if (ConnectNamedPipe(pipe, &io)) return ErrorCode::ok;
    const auto error = GetLastError();
    if (error == ERROR_PIPE_CONNECTED) return ErrorCode::ok;
    if (error != ERROR_IO_PENDING) return ErrorCode::pipe_disconnected;
    DWORD bytes{};
    return finish_io(pipe, io, cancel, bytes);
}

ErrorCode transfer(HANDLE pipe, HANDLE event, HANDLE cancel, bool write, void* buffer, DWORD length) {
    auto* cursor = static_cast<std::byte*>(buffer);
    while (length) {
        OVERLAPPED io{};
        io.hEvent = event;
        DWORD bytes{};
        BOOL done = write ? WriteFile(pipe, cursor, length, &bytes, &io)
                          : ReadFile(pipe, cursor, length, &bytes, &io);
        if (!done) {
            if (GetLastError() != ERROR_IO_PENDING) return ErrorCode::pipe_disconnected;
            const auto result = finish_io(pipe, io, cancel, bytes);
            if (result != ErrorCode::ok) return result;
        }
        if (!bytes) return ErrorCode::pipe_disconnected;
        length -= bytes;
        cursor += bytes;
    }
    return ErrorCode::ok;
}

ErrorCode start_companion(const ProcessInfo& target, const std::filesystem::path& directory,
                          const std::wstring& name, HANDLE cancel) {
    if (target.machine == MachineType::x64)
        return inject_hook_dll(target.pid, directory / L"TimeTransleHook64.dll", name);
    if (target.machine != MachineType::x86) return ErrorCode::architecture_unsupported;
    const auto helper = directory / L"TimeTransleInjector32.exe";
    auto args = L"\"" + helper.wstring() + L"\" " + std::to_wstring(target.pid) + L" " + name;
    STARTUPINFOW startup{.cb = sizeof(STARTUPINFOW)};
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(helper.c_str(), args.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, directory.c_str(), &startup, &info)) return ErrorCode::dll_load_failed;
    UniqueHandle process(info.hProcess), thread(info.hThread);
    HANDLE events[]{cancel, process.get()};
    const auto wait = WaitForMultipleObjects(2, events, FALSE, 15000);
    if (wait != WAIT_OBJECT_0 + 1) {
        TerminateProcess(process.get(), static_cast<UINT>(ErrorCode::timeout));
        WaitForSingleObject(process.get(), INFINITE);
        return wait == WAIT_TIMEOUT ? ErrorCode::timeout : ErrorCode::pipe_disconnected;
    }
    DWORD code{};
    return GetExitCodeProcess(process.get(), &code) ? static_cast<ErrorCode>(code) : ErrorCode::internal_error;
}

void terminate_suspended_process(const std::uint32_t pid, UniqueHandle& main_thread) {
    if (!main_thread.valid()) return;
    UniqueHandle process(OpenProcess(PROCESS_TERMINATE, FALSE, pid));
    if (process.valid()) TerminateProcess(process.get(), 1);
    main_thread.reset();
}

void terminate_by_pid(std::uint32_t pid) {
    UniqueHandle process(OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid));
    if (process.valid() && TerminateProcess(process.get(), ERROR_PROCESS_ABORTED))
        WaitForSingleObject(process.get(), 2000);
}

struct RunCleanup {
    LaunchContext& launch_context;
    std::uint32_t pid;

    ~RunCleanup() {
        terminate_suspended_process(pid, launch_context.main_thread);
    }
};
}

HookClient::~HookClient() {
    stop(false);
    if (commit_failed_.load()) terminate_target();
    audio_sink_.stop();
}

void HookClient::start(ProcessInfo target, std::filesystem::path directory, bool sleep_scaling,
                       bool enable_savestate, Listener listener, SavestateListener savestate_listener,
                       LaunchContext launch_context) {
    stop(true);
    audio_sink_.stop();
    terminate_requested_.store(false);
    cancel_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    stopping_ = false;
    {
        std::lock_guard lock(mutex_);
        target_pid_ = target.pid;
    }
    worker_ = std::thread([this, target = std::move(target), directory = std::move(directory),
                           sleep_scaling, enable_savestate, listener = std::move(listener),
                           savestate_listener = std::move(savestate_listener),
                           launch_context = std::move(launch_context)]() mutable {
        snapshot_engine_.clear();
        commit_failed_.store(snapshot_engine_.has_commit_failure());
        const auto error = run(target, directory, sleep_scaling, enable_savestate,
                               std::move(launch_context), listener, savestate_listener);
        const bool terminate = terminate_requested_.exchange(false);
        if (terminate && !snapshot_engine_.terminate_target()) terminate_by_pid(target.pid);
        if (terminate || snapshot_engine_.target_exited()) {
            audio_sink_.stop();
        } else {
            // A detached software renderer still writes to its audio pipe.
            audio_sink_.set_paused(false);
        }
        snapshot_engine_.clear();
        commit_failed_.store(snapshot_engine_.has_commit_failure());
        std::lock_guard lock(mutex_);
        connected_ = false;
        if (!stopping_ && error != ErrorCode::ok) listener(StatusPacket{.error = error});
    });
}

void HookClient::submit(CommandPacket command) { enqueue(command); }
bool HookClient::save_slot(std::size_t slot) { return enqueue(SlotCommand{SlotOp::save, slot}); }
bool HookClient::load_slot(std::size_t slot) { return enqueue(SlotCommand{SlotOp::load, slot}); }
bool HookClient::clear_slot(std::size_t slot) { return enqueue(SlotCommand{SlotOp::clear, slot}); }

bool HookClient::enqueue(Work work) {
    std::lock_guard lock(mutex_);
    if (!connected_ || stopping_) return false;
    const auto* command = std::get_if<CommandPacket>(&work);
    const auto* last = commands_.empty() ? nullptr : std::get_if<CommandPacket>(&commands_.back());
    const auto* slot = std::get_if<SlotCommand>(&work);
    const auto* last_slot = commands_.empty() ? nullptr : std::get_if<SlotCommand>(&commands_.back());
    if ((command && last && command->op == CommandOp::set_speed && last->op == command->op) ||
        (slot && last_slot && slot->op != SlotOp::clear && last_slot->op == slot->op))
        commands_.back() = work;
    else
        commands_.push_back(work);
    changed_.notify_one();
    return true;
}

void HookClient::terminate_target() {
    std::uint32_t pid{};
    {
        std::lock_guard lock(mutex_);
        pid = target_pid_;
        terminate_requested_.store(true);
    }
    stop(false);
    if (terminate_requested_.exchange(false) && pid) {
        terminate_by_pid(pid);
        target_pid_ = 0;
    }
}

void HookClient::stop(bool graceful) {
    if (!worker_.joinable()) return;
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        commands_.clear();
        if (graceful && connected_ && !commit_failed_.load())
            commands_.push_back(CommandPacket{.op = CommandOp::shutdown});
        else SetEvent(cancel_.get());
    }
    changed_.notify_one();
    worker_.join();
    if (!commit_failed_.load()) target_pid_ = 0;
    cancel_.reset();
}

ErrorCode HookClient::run(const ProcessInfo& target, const std::filesystem::path& directory,
                          bool sleep_scaling, bool enable_savestate, LaunchContext launch_context,
                          const Listener& listener,
                          const SavestateListener& savestate_listener) {
    RunCleanup cleanup{launch_context, target.pid};
    const auto safety = inspect_target_safety(target.pid, target.creation_time);
    if (safety != ErrorCode::ok) return safety;
    if (!launch_context.audio_pipe_name.empty() && !audio_sink_.start(launch_context.audio_pipe_name))
        return ErrorCode::internal_error;
    if (enable_savestate && !snapshot_engine_.attach_session(target.pid, launch_context.main_tid))
        return ErrorCode::savestate_unavailable;

    const auto name = L"\\\\.\\pipe\\TimeTransle." + std::to_wstring(GetCurrentProcessId()) +
                      L"." + std::to_wstring(++next_pipe);
    auto pipe = make_pipe(name);
    UniqueHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!pipe.valid() || !event.valid() || !cancel_.valid()) return ErrorCode::internal_error;
    if (WaitForSingleObject(cancel_.get(), 0) == WAIT_OBJECT_0) return ErrorCode::ok;
    auto result = start_companion(target, directory, name, cancel_.get());
    if (result != ErrorCode::ok) return result;
    result = connect_pipe(pipe.get(), event.get(), cancel_.get());
    if (result != ErrorCode::ok) return result;
    ULONG peer{};
    if (!GetNamedPipeClientProcessId(pipe.get(), &peer) || peer != target.pid) return ErrorCode::access_denied;

    StatusPacket status{};
    const auto exchange = [&](CommandPacket command) {
        auto error = transfer(pipe.get(), event.get(), cancel_.get(), true, &command, sizeof(command));
        if (error != ErrorCode::ok) return error;
        error = transfer(pipe.get(), event.get(), cancel_.get(), false, &status, sizeof(status));
        if (error == ErrorCode::ok && status.magic != ipc_magic) return ErrorCode::pipe_disconnected;
        return error;
    };
    result = exchange({.op = enable_savestate ? CommandOp::enable_savestate : CommandOp::get_status});
    if (result != ErrorCode::ok) return result;
    if (status.error != ErrorCode::ok) return status.error;
    {
        std::lock_guard lock(mutex_);
        if (stopping_) return ErrorCode::ok;
    }
    if (launch_context.main_thread.valid()) {
        if (ResumeThread(launch_context.main_thread.get()) == static_cast<DWORD>(-1))
            return ErrorCode::internal_error;
        launch_context.main_thread.reset();
    }
    {
        std::lock_guard lock(mutex_);
        if (stopping_) return ErrorCode::ok;
        connected_ = true;
        if (sleep_scaling) commands_.push_back(CommandPacket{.op = CommandOp::set_sleep_scaling, .flag = 1});
    }
    audio_sink_.set_paused(status.paused != 0);
    listener(status);

    const auto operate = [&](SlotCommand command) {
        const auto [op, slot] = command;
        SavestateSnapshotView view{.slots = snapshot_engine_.slot_info(),
                                   .health_flags = snapshot_engine_.health_flags(),
                                   .commit_failed = snapshot_engine_.has_commit_failure()};
        view.busy = true;
        savestate_listener(view);
        SnapshotEngine::OperationResult res{};
        const bool recovering = view.commit_failed && op != SlotOp::save;
        const bool paused = status.paused != 0;
        const bool parked = !view.commit_failed && status.savestate_ready &&
            snapshot_engine_.park_barrier(res.detail, paused ? 400U : 3000U, cancel_.get());
        if (recovering || parked) {
            try {
                if (op == SlotOp::clear) {
                    res.ok = snapshot_engine_.clear_slot(slot, cancel_.get());
                    if (!res.ok) res.detail = "clear_slot failed";
                } else if (op == SlotOp::save) {
                    result = exchange({.op = CommandOp::get_status});
                    if (result != ErrorCode::ok || status.error != ErrorCode::ok) {
                        res.error = result != ErrorCode::ok ? result : status.error;
                        res.detail = "IPC get_status failed";
                    } else if (!status.savestate_ready) {
                        res.error = ErrorCode::savestate_unavailable;
                        res.detail = "savestate not ready after park_barrier";
                    } else {
                        res = snapshot_engine_.save(slot, status.virtual_qpc, status.audio_virtual_qpc,
                                                    status.cs_list_rva, cancel_.get());
                    }
                } else {
                    res = snapshot_engine_.load(slot, cancel_.get());
                    if (res.ok) {
                        const bool flushed = audio_sink_.flush();
                        result = exchange({.op = CommandOp::restore_virtual_qpc, .int_value = res.saved_virtual_qpc});
                        res.ok = result == ErrorCode::ok && status.error == ErrorCode::ok;
                        if (!res.ok) {
                            res.error = ErrorCode::savestate_commit_failed;
                            res.detail = "IPC restore_virtual_qpc failed";
                            snapshot_engine_.enter_commit_failure(res.detail);
                        }
                        if (!flushed && !launch_context.audio_pipe_name.empty())
                            log_line("audio", "Reader did not acknowledge the load flush");
                    }
                }
            } catch (const std::bad_alloc&) {
                res.ok = false;
                res.error = ErrorCode::savestate_failed;
                res.detail = "snapshot allocation failed";
            }
        } else {
            res.error = status.savestate_ready ? ErrorCode::savestate_busy : ErrorCode::savestate_unavailable;
            if (!status.savestate_ready) res.detail = "savestate not ready";
            else if (paused && res.detail.starts_with("park_barrier wait=timeout"))
                res.detail = "游戏处于暂停状态，未到达帧边界，请先继续运行后再存/读档";
        }
        view.commit_failed = snapshot_engine_.has_commit_failure();
        commit_failed_.store(view.commit_failed);
        if ((parked || recovering) && !view.commit_failed) snapshot_engine_.release_barrier();
        view.busy = false;
        if (!res.ok) {
            view.error = res.error == ErrorCode::ok ? ErrorCode::savestate_failed : res.error;
            view.error_detail = std::move(res.detail);
        } else if (op == SlotOp::save) {
            view.notice = std::format("槽位 {} 已存档 · {:.1f} MB ({:.0f} ms)", slot + 1, res.size_mb, res.duration_ms);
        } else if (op == SlotOp::load) {
            view.notice = std::format("槽位 {} 读档完成 ({:.0f} ms)", slot + 1, res.duration_ms);
        }
        view.slots = snapshot_engine_.slot_info();
        view.health_flags = snapshot_engine_.health_flags();
        if (view.error != ErrorCode::ok) {
            const auto operation = op == SlotOp::save ? "save" : op == SlotOp::load ? "load" : "clear";
            log_line("savestate", std::format("operate failed pid={} op={} slot={} error={} detail={} health_flags={:#x}",
                     target.pid, operation, slot + 1, to_string(view.error), view.error_detail, view.health_flags));
        }
        savestate_listener(std::move(view));
    };

    std::chrono::steady_clock::time_point pending_since{};
    Work work;
    bool has_work = false;
    for (;;) {
        if (terminate_requested_.load()) return ErrorCode::ok;
        const auto* command = has_work ? std::get_if<CommandPacket>(&work) : nullptr;
        const bool failed = snapshot_engine_.has_commit_failure();
        if (failed && snapshot_engine_.target_exited()) return ErrorCode::target_exited;
        if (has_work && (!failed || (!command && std::get<SlotCommand>(work).op != SlotOp::save))) {
            if (command) {
                result = exchange(*command);
                if (result != ErrorCode::ok) return result;
                if (command->op == CommandOp::shutdown) return ErrorCode::ok;
                if (status.error == ErrorCode::ok) {
                    audio_sink_.set_paused(status.paused != 0);
                    listener(status);
                } else if (status.error != ErrorCode::invalid_argument) return status.error;
            } else {
                operate(std::get<SlotCommand>(work));
                if (result != ErrorCode::ok && !snapshot_engine_.has_commit_failure()) return result;
            }
        }

        std::unique_lock lock(mutex_);
        auto ready = [this] { return stopping_ || !commands_.empty(); };
        bool timed_out = false;
        if (snapshot_engine_.has_commit_failure()) {
            changed_.wait_for(lock, 250ms, ready);
        } else if (status.savestate_enabled && !status.savestate_ready) {
            timed_out = !changed_.wait_for(lock, 250ms, ready);
        } else if (status.effect == EffectState::pending) {
            const auto now = std::chrono::steady_clock::now();
            if (pending_since == decltype(pending_since){} || (command && command->op != CommandOp::get_status))
                pending_since = now;
            timed_out = !changed_.wait_for(lock, now - pending_since < 2s ? 20ms : 250ms, ready);
        } else {
            pending_since = {};
            changed_.wait(lock, ready);
        }
        if (!commands_.empty()) {
            work = commands_.front();
            commands_.pop_front();
            has_work = true;
        } else if (stopping_) return ErrorCode::ok;
        else if (timed_out) {
            work = CommandPacket{};
            has_work = true;
        }
        else has_work = false;
    }
}
} // namespace timetransle::controller
