#include <array>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string_view>

#include "timetransle/shared/injector_core.hpp"
#include "timetransle/shared/win_handle.hpp"

namespace {

[[nodiscard]] std::filesystem::path self_directory() {
    std::array<wchar_t, 32'768> buffer{};
    const auto len = GetModuleFileNameW(
        nullptr,
        buffer.data(),
        static_cast<DWORD>(buffer.size()));
    if (len == 0 || len == buffer.size()) {
        return {};
    }
    return std::filesystem::path{std::wstring_view{buffer.data(), len}}
        .parent_path();
}

}  // namespace

int wmain(const int argc, wchar_t** const argv) {
    if (argc != 3) {
        return static_cast<int>(timetransle::ErrorCode::invalid_argument);
    }

    wchar_t* end{};
    const auto raw_pid = wcstoul(argv[1], &end, 10);
    if (end == argv[1] || *end != L'\0' || raw_pid == 0) {
        return static_cast<int>(timetransle::ErrorCode::invalid_argument);
    }

    const auto dir = self_directory();
    if (dir.empty()) {
        return static_cast<int>(timetransle::ErrorCode::dll_not_found);
    }

    const auto result = timetransle::inject_hook_dll(
        static_cast<std::uint32_t>(raw_pid),
        dir / L"TimeTransleHook32.dll",
        argv[2]);
    return static_cast<int>(result);
}
