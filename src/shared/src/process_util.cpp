#include "timetransle/shared/process_util.hpp"
#include "timetransle/shared/win_handle.hpp"

#include <TlHelp32.h>
#include <dwmapi.h>

#include <algorithm>
#include <unordered_map>

namespace timetransle {
namespace {

MachineType machine_type(HANDLE process) {
    USHORT machine{}, native{};
    if (!IsWow64Process2(process, &machine, &native)) return MachineType::unknown;
    switch (machine == IMAGE_FILE_MACHINE_UNKNOWN ? native : machine) {
        case IMAGE_FILE_MACHINE_I386: return MachineType::x86;
        case IMAGE_FILE_MACHINE_AMD64: return MachineType::x64;
        case IMAGE_FILE_MACHINE_ARM64: return MachineType::arm64;
        default: return MachineType::unknown;
    }
}

bool supported(MachineType machine) {
    return machine == MachineType::x86 || machine == MachineType::x64;
}

std::optional<std::uint64_t> creation_time(HANDLE process) {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return std::nullopt;
    return (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

std::optional<DWORD> integrity_rid(HANDLE process) {
    HANDLE raw{};
    if (!OpenProcessToken(process, TOKEN_QUERY, &raw)) return std::nullopt;
    UniqueHandle token(raw);
    DWORD size{};
    GetTokenInformation(raw, TokenIntegrityLevel, nullptr, 0, &size);
    if (size == 0) return std::nullopt;
    std::vector<std::byte> data(size);
    if (!GetTokenInformation(raw, TokenIntegrityLevel, data.data(), size, &size)) return std::nullopt;
    const auto sid = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(data.data())->Label.Sid;
    const auto count = *GetSidSubAuthorityCount(sid);
    if (count == 0) return std::nullopt;
    return *GetSidSubAuthority(sid, count - 1U);
}

using Titles = std::unordered_map<DWORD, std::wstring>;

BOOL CALLBACK collect_title(HWND hwnd, LPARAM context) {
    DWORD pid{};
    GetWindowThreadProcessId(hwnd, &pid);
    auto& titles = *reinterpret_cast<Titles*>(context);
    if (pid == GetCurrentProcessId() || titles.contains(pid) || !IsWindowVisible(hwnd) ||
        (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
    DWORD cloaked{};
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked) return TRUE;
    const int length = GetWindowTextLengthW(hwnd);
    if (length > 0) {
        std::wstring title(static_cast<size_t>(length) + 1, L'\0');
        const int copied = GetWindowTextW(hwnd, title.data(), length + 1);
        if (copied > 0) {
            title.resize(static_cast<size_t>(copied));
            titles.emplace(pid, std::move(title));
        }
    }
    return TRUE;
}

}  // namespace

std::optional<ProcessInfo> query_process(std::uint32_t pid) {
    UniqueHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process.valid()) return std::nullopt;
    const auto created = creation_time(process.get());
    if (!created) return std::nullopt;
    ProcessInfo info{};
    info.pid = pid;
    info.creation_time = *created;
    info.machine = machine_type(process.get());
    DWORD length = 32768;
    info.path.resize(length);
    if (!QueryFullProcessImageNameW(process.get(), 0, info.path.data(), &length)) return std::nullopt;
    info.path.resize(length);
    info.name = info.path.substr(info.path.find_last_of(L"\\/") + 1);
    return info;
}

ErrorCode inspect_target_safety(std::uint32_t pid, std::uint64_t expected_creation_time) {
    UniqueHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process.valid()) {
        return GetLastError() == ERROR_INVALID_PARAMETER ? ErrorCode::target_exited : ErrorCode::access_denied;
    }
    DWORD exit_code{};
    if (!GetExitCodeProcess(process.get(), &exit_code)) return ErrorCode::access_denied;
    if (exit_code != STILL_ACTIVE) return ErrorCode::target_exited;
    const auto created = creation_time(process.get());
    if (!created) return ErrorCode::access_denied;
    if (expected_creation_time && *created != expected_creation_time) return ErrorCode::target_exited;
    if (!supported(machine_type(process.get()))) return ErrorCode::architecture_unsupported;
    PROCESS_PROTECTION_LEVEL_INFORMATION protection{};
    if (!GetProcessInformation(process.get(), ProcessProtectionLevelInfo, &protection, sizeof(protection)))
        return ErrorCode::access_denied;
    if (protection.ProtectionLevel != PROTECTION_LEVEL_NONE) return ErrorCode::protected_process;
    BOOL critical{};
    if (!IsProcessCritical(process.get(), &critical)) return ErrorCode::access_denied;
    if (critical) return ErrorCode::critical_process;
    const auto target = integrity_rid(process.get());
    const auto current = integrity_rid(GetCurrentProcess());
    if (!target || !current) return ErrorCode::access_denied;
    return *target > *current ? ErrorCode::elevation_required : ErrorCode::ok;
}

std::vector<ProcessInfo> enumerate_processes() {
    Titles titles;
    EnumWindows(collect_title, reinterpret_cast<LPARAM>(&titles));
    std::vector<ProcessInfo> result;
    UniqueHandle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!snapshot.valid() || !Process32FirstW(snapshot.get(), &entry)) return result;
    do {
        const auto pid = entry.th32ProcessID;
        if (pid == 0 || pid == 4 || pid == GetCurrentProcessId()) continue;
        auto info = query_process(pid);
        if (!info || !supported(info->machine)) continue;
        if (auto it = titles.find(pid); it != titles.end()) {
            info->has_window = true;
            info->window_title = std::move(it->second);
        }
        result.push_back(std::move(*info));
    } while (Process32NextW(snapshot.get(), &entry));
    std::sort(result.begin(), result.end(), [](const ProcessInfo& a, const ProcessInfo& b) {
        if (a.has_window != b.has_window) return a.has_window;
        const auto& left = a.has_window ? a.window_title : a.name;
        const auto& right = b.has_window ? b.window_title : b.name;
        const int order = CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE);
        return order == CSTR_EQUAL ? a.pid < b.pid : order == CSTR_LESS_THAN;
    });
    return result;
}

}  // namespace timetransle
