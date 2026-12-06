#pragma once

#include "timetransle/shared/ipc_protocol.hpp"

#include <optional>
#include <string>
#include <vector>

namespace timetransle {

enum class MachineType : std::uint8_t { unknown, x86, x64, arm64 };

struct ProcessInfo {
    std::uint32_t pid{};
    std::uint64_t creation_time{};
    MachineType machine{MachineType::unknown};
    std::wstring name;
    std::wstring path;
    std::wstring window_title;
    bool has_window{};
};

std::optional<ProcessInfo> query_process(std::uint32_t pid);
ErrorCode inspect_target_safety(std::uint32_t pid, std::uint64_t expected_creation_time = 0);
std::vector<ProcessInfo> enumerate_processes();

}  // namespace timetransle
