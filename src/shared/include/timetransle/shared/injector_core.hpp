#pragma once

#include <cstdint>
#include <filesystem>
#include <string_view>

#include "timetransle/shared/ipc_protocol.hpp"

namespace timetransle {

[[nodiscard]] ErrorCode inject_hook_dll(
    std::uint32_t pid,
    const std::filesystem::path& hook_dll_path,
    std::wstring_view pipe_name);

}  // namespace timetransle
