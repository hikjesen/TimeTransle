#include "hook_client.hpp"
#include "timetransle/shared/injector_core.hpp"

#include <atomic>
#include <chrono>
#include <format>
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
}

HookClient::~HookClient() { stop(false); }

void HookClient::start(ProcessInfo target, std::filesystem::path directory, bool sleep_scaling,
                       bool enable_savestate, Listener listener, SavestateListener savestate_listener) {
    stop(true);
    cancel_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    stopping_ = false;
    worker_ = std::thread([this, target = std::move(target), directory = std::move(directory),
                           sleep_scaling, enable_savestate, listener = std::move(listener),
                           savestate_listener = std::move(savestate_listener)] {
        const auto error = run(target, directory, sleep_scaling, enable_savestate, listener, savestate_listener);
        snapshot_engine_.clear();
        std::lock_guard lock(mutex_);
        connected_ = false;
        if (!stopping_ && error != ErrorCode::ok) listener(StatusPacket{.error = error});
    });
}

void HookClient::submit(CommandPacket command) { enqueue(command); }
void HookClient::save_slot(std::size_t slot) { enqueue(SlotCommand{SlotOp::save, slot}); }
void HookClient::load_slot(std::size_t slot) { enqueue(SlotCommand{SlotOp::load, slot}); }
void HookClient::clear_slot(std::size_t slot) { enqueue(SlotCommand{SlotOp::clear, slot}); }

void HookClient::enqueue(Work work) {
    std::lock_guard lock(mutex_);
    if (!connected_ || stopping_) return;
    const auto* command = std::get_if<CommandPacket>(&work);
    const auto* last = commands_.empty() ? nullptr : std::get_if<CommandPacket>(&commands_.back());
    if (command && last && command->op == CommandOp::set_speed && last->op == command->op)
        commands_.back() = work;
    else
        commands_.push_back(work);
    changed_.notify_one();
}

void HookClient::stop(bool graceful) {
    if (!worker_.joinable()) return;
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        commands_.clear();
        if (graceful && connected_) commands_.push_back(CommandPacket{.op = CommandOp::shutdown});
        else SetEvent(cancel_.get());
    }
    changed_.notify_one();
    worker_.join();
    cancel_.reset();
}

ErrorCode HookClient::run(const ProcessInfo& target, const std::filesystem::path& directory,
                          bool sleep_scaling, bool enable_savestate, const Listener& listener,
                          const SavestateListener& savestate_listener) {
    const auto safety = inspect_target_safety(target.pid, target.creation_time);
    if (safety != ErrorCode::ok) return safety;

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
    if (enable_savestate && !snapshot_engine_.attach_session(target.pid)) return ErrorCode::savestate_unavailable;
    {
        std::lock_guard lock(mutex_);
        if (stopping_) return ErrorCode::ok;
        connected_ = true;
        if (sleep_scaling) commands_.push_back(CommandPacket{.op = CommandOp::set_sleep_scaling, .flag = 1});
    }

    StatusPacket status{};
    const auto exchange = [&](CommandPacket command) {
        auto error = transfer(pipe.get(), event.get(), cancel_.get(), true, &command, sizeof(command));
        if (error != ErrorCode::ok) return error;
        error = transfer(pipe.get(), event.get(), cancel_.get(), false, &status, sizeof(status));
        if (error == ErrorCode::ok && status.magic != ipc_magic) return ErrorCode::pipe_disconnected;
        return error;
    };
    const auto operate = [&](SlotCommand command) {
        const auto [op, slot] = command;
        SavestateSnapshotView view{.slots = snapshot_engine_.slot_info()};
        if (op == SlotOp::clear) {
            if (!snapshot_engine_.clear_slot(slot)) view.error = ErrorCode::savestate_failed;
        } else {
            view.busy = true;
            savestate_listener(view);
            SnapshotEngine::OperationResult res{};
            if (status.savestate_ready && snapshot_engine_.park_barrier()) {
                try {
                    if (op == SlotOp::save) {
                        result = exchange({.op = CommandOp::get_status});
                        if (result == ErrorCode::ok && status.error == ErrorCode::ok && status.savestate_ready)
                            res = snapshot_engine_.save(slot, status.virtual_qpc, status.cs_list_rva,
                                                        status.cs_debug_slist_rva, status.sys_heap_base, status.sys_heap_size);
                    } else {
                        res = snapshot_engine_.load(slot);
                        if (res.ok) {
                            result = exchange({.op = CommandOp::restore_virtual_qpc, .int_value = res.saved_virtual_qpc});
                            res.ok = result == ErrorCode::ok && status.error == ErrorCode::ok;
                        }
                    }
                } catch (const std::bad_alloc&) {
                    res.ok = false;
                }
            }
            snapshot_engine_.release_barrier();
            view.busy = false;
            if (!res.ok) view.error = ErrorCode::savestate_failed;
            else if (op == SlotOp::save)
                view.notice = std::format("槽位 {} 已存档 · {:.1f} MB ({:.0f} ms)", slot + 1, res.size_mb, res.duration_ms);
            else view.notice = std::format("槽位 {} 读档完成 ({:.0f} ms)", slot + 1, res.duration_ms);
        }
        view.slots = snapshot_engine_.slot_info();
        savestate_listener(std::move(view));
    };

    Work work = CommandPacket{.op = enable_savestate ? CommandOp::enable_savestate : CommandOp::get_status};
    std::chrono::steady_clock::time_point pending_since{};
    for (;;) {
        const auto* command = std::get_if<CommandPacket>(&work);
        if (command) {
            result = exchange(*command);
            if (result != ErrorCode::ok) return result;
            if (command->op == CommandOp::shutdown) return ErrorCode::ok;
            if (status.error == ErrorCode::ok) listener(status);
            else if (status.error != ErrorCode::invalid_argument) return status.error;
        } else {
            operate(std::get<SlotCommand>(work));
            if (result != ErrorCode::ok) return result;
        }

        std::unique_lock lock(mutex_);
        auto ready = [this] { return stopping_ || !commands_.empty(); };
        if (status.savestate_enabled && !status.savestate_ready) {
            changed_.wait_for(lock, 250ms, ready);
        } else if (status.effect == EffectState::pending) {
            const auto now = std::chrono::steady_clock::now();
            if (pending_since == decltype(pending_since){} || (command && command->op != CommandOp::get_status))
                pending_since = now;
            changed_.wait_for(lock, now - pending_since < 2s ? 20ms : 250ms, ready);
        } else {
            pending_since = {};
            changed_.wait(lock, ready);
        }
        work = CommandPacket{};
        if (!commands_.empty()) {
            work = commands_.front();
            commands_.pop_front();
        } else if (stopping_) return ErrorCode::ok;
    }
}
} // namespace timetransle::controller
