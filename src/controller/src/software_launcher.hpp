#pragma once

#include "timetransle/shared/process_util.hpp"
#include "timetransle/shared/win_handle.hpp"

#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>

namespace timetransle::controller {
struct LaunchResult {
    ErrorCode error{ErrorCode::ok};
    std::optional<ProcessInfo> process;
    UniqueHandle main_thread;
    std::uint32_t main_tid{};
    std::wstring audio_pipe_name;
};

LaunchResult launch_with_software_renderer(const std::filesystem::path& exe_path,
                                           const std::filesystem::path& controller_dir, std::stop_token stop = {});
} // namespace timetransle::controller
