#pragma once

#include "timetransle/shared/process_util.hpp"

#include <filesystem>
#include <stop_token>

namespace timetransle::controller {
struct LaunchResult {
    ErrorCode error{ErrorCode::ok};
    std::optional<ProcessInfo> process;
};

LaunchResult launch_with_software_renderer(const std::filesystem::path& exe_path,
                                           const std::filesystem::path& controller_dir, std::stop_token stop = {});
} // namespace timetransle::controller
