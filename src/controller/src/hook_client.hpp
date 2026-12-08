#pragma once

#include "snapshot_engine.hpp"
#include "timetransle/shared/process_util.hpp"
#include "timetransle/shared/win_handle.hpp"

#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <thread>
#include <variant>

namespace timetransle::controller {
struct SavestateSnapshotView {
    bool busy{};
    std::array<SnapshotEngine::SlotInfo, SnapshotEngine::slot_count> slots{};
    std::string notice;
    ErrorCode error{ErrorCode::ok};
};

class HookClient {
public:
    using Listener = std::function<void(StatusPacket)>;
    using SavestateListener = std::function<void(SavestateSnapshotView)>;
    ~HookClient();
    void start(ProcessInfo target, std::filesystem::path directory, bool sleep_scaling, bool enable_savestate,
               Listener listener, SavestateListener savestate_listener);
    void save_slot(std::size_t slot);
    void load_slot(std::size_t slot);
    void clear_slot(std::size_t slot);
    void submit(CommandPacket command);
    void stop(bool graceful);

private:
    enum class SlotOp { save, load, clear };
    struct SlotCommand { SlotOp op; std::size_t slot; };
    using Work = std::variant<CommandPacket, SlotCommand>;
    void enqueue(Work work);
    ErrorCode run(const ProcessInfo& target, const std::filesystem::path& directory,
                  bool sleep_scaling, bool enable_savestate, const Listener& listener,
                  const SavestateListener& savestate_listener);
    SnapshotEngine snapshot_engine_;
    UniqueHandle cancel_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Work> commands_;
    bool connected_{};
    bool stopping_{};
    std::thread worker_;
};
} // namespace timetransle::controller
