#pragma once

#include "timetransle/shared/process_util.hpp"
#include "timetransle/shared/win_handle.hpp"

#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <thread>

namespace timetransle::controller {
class HookClient {
public:
    using Listener = std::function<void(StatusPacket)>;
    ~HookClient();
    void start(ProcessInfo target, std::filesystem::path directory, bool sleep_scaling, Listener listener);
    void submit(CommandPacket command);
    void stop(bool graceful);

private:
    ErrorCode run(const ProcessInfo& target, const std::filesystem::path& directory,
                  bool sleep_scaling, const Listener& listener);
    UniqueHandle cancel_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<CommandPacket> commands_;
    bool connected_{};
    bool stopping_{};
    std::thread worker_;
};
} // namespace timetransle::controller
