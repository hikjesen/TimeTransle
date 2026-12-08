#include "app_window.hpp"
#include <shellapi.h>
#include <limits>

namespace {
bool parse_decimal(const wchar_t* text, std::uint64_t& value) {
    if (*text < L'0' || *text > L'9') return false;
    wchar_t* end{};
    errno = 0;
    value = std::wcstoull(text, &end, 10);
    return *end == L'\0' && errno != ERANGE && value != 0;
}
}

int APIENTRY wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command) {
    using namespace timetransle::controller;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int count{};
    auto args = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!args) return ERROR_INVALID_PARAMETER;
    std::optional<TargetIdentity> target;
    if (count == 4 && (std::wstring_view(args[1]) == L"--elevated-target" ||
                       std::wstring_view(args[1]) == L"--elevated-savestate")) {
        std::uint64_t pid{}, creation{};
        if (parse_decimal(args[2], pid) && pid <= std::numeric_limits<std::uint32_t>::max() &&
            parse_decimal(args[3], creation))
            target = {static_cast<std::uint32_t>(pid), creation, std::wstring_view(args[1]) == L"--elevated-savestate"};
    }
    LocalFree(args);
    if (count != 1 && !target) return ERROR_INVALID_PARAMETER;
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return ERROR_DLL_INIT_FAILED;
    const int result = AppWindow(instance, show_command, target).run();
    CoUninitialize();
    return result;
}
