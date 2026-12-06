#include "timetransle/shared/log.hpp"

#include <Windows.h>
#include <format>
#include <fstream>
#include <mutex>

namespace timetransle {

std::optional<std::filesystem::path> log_directory() {
    const auto size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (size == 0) return std::nullopt;
    std::wstring root(size, L'\0');
    const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", root.data(), size);
    if (length == 0 || length >= size) return std::nullopt;
    root.resize(length);
    auto path = std::filesystem::path(root) / L"TimeTransle" / L"logs";
    std::error_code error;
    std::filesystem::create_directories(path, error);
    if (error) return std::nullopt;
    return path;
}

void log_line(std::string_view tag, std::string_view message) noexcept {
    try {
        static std::mutex mutex;
        std::lock_guard lock(mutex);
        const auto directory = log_directory();
        if (!directory) return;
        SYSTEMTIME utc{};
        GetSystemTime(&utc);
        std::ofstream stream(*directory / L"timetransle.log", std::ios::app | std::ios::binary);
        stream << std::format("[{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z] [{}] {}\n",
            utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond, tag, message);
    } catch (...) {
        // Diagnostics are best effort.
    }
}

}  // namespace timetransle
