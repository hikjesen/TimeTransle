#pragma once

#include "audio_sink.hpp"
#include "snapshot_engine.hpp"
#include "timetransle/shared/process_util.hpp"
#include "timetransle/shared/win_handle.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <variant>

namespace timetransle::controller {
struct LaunchContext {
    UniqueHandle main_thread;
    std::uint32_t main_tid{};
    std::wstring audio_pipe_name;
};

struct SavestateSnapshotView {
    bool busy{};
    std::array<SnapshotEngine::SlotInfo, SnapshotEngine::slot_count> slots{};
    std::string notice;
    ErrorCode error{ErrorCode::ok};
    std::uint32_t health_flags{};
    bool commit_failed{};
    std::string error_detail;
};

class HookClient {
public:
    using Listener = std::function<void(StatusPacket)>;
    using SavestateListener = std::function<void(SavestateSnapshotView)>;
    ~HookClient();
    void start(ProcessInfo target, std::filesystem::path directory, bool sleep_scaling, bool enable_savestate,
               Listener listener, SavestateListener savestate_listener, LaunchContext launch_context = {});
    bool save_slot(std::size_t slot);
    bool load_slot(std::size_t slot);
    bool clear_slot(std::size_t slot);
    void submit(CommandPacket command);
    void terminate_target();
    void stop(bool graceful);

private:
    enum class SlotOp { save, load, clear };
    struct SlotCommand { SlotOp op; std::size_t slot; };
    using Work = std::variant<CommandPacket, SlotCommand>;
    bool enqueue(Work work);
    ErrorCode run(const ProcessInfo& target, const std::filesystem::path& directory,
                  bool sleep_scaling, bool enable_savestate, LaunchContext launch_context,
                  const Listener& listener,
                  const SavestateListener& savestate_listener);
    SnapshotEngine snapshot_engine_;
    AudioSink audio_sink_;
    UniqueHandle cancel_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Work> commands_;
    std::uint32_t target_pid_{};
    bool connected_{};
    bool stopping_{};
    std::atomic<bool> commit_failed_{false};
    std::atomic<bool> terminate_requested_{false};
    std::thread worker_;
};
} // namespace timetransle::controller
