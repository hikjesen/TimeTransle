#pragma once

#include <filesystem>
#include <optional>
#include <string_view>

namespace timetransle {

std::optional<std::filesystem::path> log_directory();
void log_line(std::string_view tag, std::string_view message) noexcept;

}  // namespace timetransle
