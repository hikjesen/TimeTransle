#include "software_launcher.hpp"
#include "timetransle/shared/win_handle.hpp"

#include <shlobj.h>
#include <winioctl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <vector>

namespace timetransle::controller {
namespace {
namespace fs = std::filesystem;
constexpr std::array dxvk_names{L"d3d8.dll", L"d3d9.dll", L"d3d10core.dll", L"d3d11.dll", L"dxgi.dll"};
constexpr std::array dsoal_names{L"dsound.dll", L"dsoal-aldrv.dll"};
std::atomic_uint64_t next_audio_pipe{};

MachineType pe_machine(const fs::path& exe) {
    std::ifstream file(exe, std::ios::binary);
    IMAGE_DOS_HEADER dos{};
    DWORD signature{};
    IMAGE_FILE_HEADER header{};
    if (file.read(reinterpret_cast<char*>(&dos), sizeof(dos)) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
        file.seekg(dos.e_lfanew) && file.read(reinterpret_cast<char*>(&signature), sizeof(signature)) &&
        signature == IMAGE_NT_SIGNATURE && file.read(reinterpret_cast<char*>(&header), sizeof(header))) {
        if (header.Machine == IMAGE_FILE_MACHINE_I386) return MachineType::x86;
        if (header.Machine == IMAGE_FILE_MACHINE_AMD64) return MachineType::x64;
    }
    return MachineType::unknown;
}

fs::path shadow_path(const fs::path& exe) {
    PWSTR local{};
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) return {};
    const auto root = fs::path(local) / L"TimeTransle" / L"launch";
    CoTaskMemFree(local);
    auto stem = exe.stem().wstring().substr(0, 120);
    for (auto& c : stem)
        if (!iswalnum(c) && c != L'-' && c != L'_') c = L'_';
    std::uint64_t key = 14695981039346656037ULL;
    for (const char8_t c : exe.u8string()) {
        key ^= c;
        key *= 1099511628211ULL;
    }
    return root / std::format(L"{}_{:016x}", stem, key);
}

bool renderer_name(const fs::path& name) {
    const auto matches = [&](const wchar_t* dll) { return _wcsicmp(name.c_str(), dll) == 0; };
    return std::ranges::any_of(dxvk_names, matches) || std::ranges::any_of(dsoal_names, matches) ||
           matches(L"opengl32.dll") || matches(L"vulkan_lvp.dll") || matches(L"alsoft.ini");
}

// Remove a shadow name without following it, including dangling file/directory links.
bool unlink_entry(const fs::path& path, DWORD attributes) {
    if (attributes == INVALID_FILE_ATTRIBUTES) return true;
    if (attributes & FILE_ATTRIBUTE_DIRECTORY)
        return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) && RemoveDirectoryW(path.c_str());
    return DeleteFileW(path.c_str()) != FALSE;
}

bool stage_file(const fs::path& source, const fs::path& dest, bool game_file, bool must_copy = false) {
    const auto attrs = GetFileAttributesW(dest.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        std::error_code ec;
        if (fs::equivalent(source, dest, ec)) return true;
        if (!(attrs & FILE_ATTRIBUTE_REPARSE_POINT) && fs::file_size(source) == fs::file_size(dest) &&
            fs::last_write_time(source) == fs::last_write_time(dest)) return true;
    }
    if (!unlink_entry(dest, attrs)) return false;
    if (CreateHardLinkW(dest.c_str(), source.c_str(), nullptr)) return true;
    if (game_file) {
        if (CreateSymbolicLinkW(dest.c_str(), source.c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE))
            return true;
        // Large cross-volume data blobs (e.g. 400MB+ audio/pak files) are read via CWD = game_dir.
        if (!must_copy && fs::file_size(source) > 64ULL * 1024 * 1024) return true;
    }
    return CopyFileW(source.c_str(), dest.c_str(), TRUE) != FALSE;
}

bool stage_junction(const fs::path& source, const fs::path& dest) {
    const auto attrs = GetFileAttributesW(dest.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        std::error_code ec;
        if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) && fs::equivalent(source, dest, ec)) return true;
        if (!unlink_entry(dest, attrs)) return false;
    }
    const auto& path = source.native();
    const auto substitute = path.starts_with(L"\\\\") ? L"\\??\\UNC\\" + path.substr(2) : L"\\??\\" + path;
    struct Header {
        DWORD tag;
        WORD data_length, reserved;
        WORD substitute_offset, substitute_length, print_offset, print_length;
    };
    const auto sub_bytes = substitute.size() * sizeof(wchar_t);
    const auto print_bytes = path.size() * sizeof(wchar_t);
    const auto size = sizeof(Header) + sub_bytes + print_bytes + 2 * sizeof(wchar_t);
    if (size > MAXIMUM_REPARSE_DATA_BUFFER_SIZE) return false;
    const Header header{IO_REPARSE_TAG_MOUNT_POINT, static_cast<WORD>(size - 8), 0,
                        0, static_cast<WORD>(sub_bytes), static_cast<WORD>(sub_bytes + sizeof(wchar_t)),
                        static_cast<WORD>(print_bytes)};
    std::vector<std::byte> buffer(size);
    std::memcpy(buffer.data(), &header, sizeof(header));
    std::memcpy(buffer.data() + sizeof(header), substitute.c_str(), sub_bytes);
    std::memcpy(buffer.data() + sizeof(header) + header.print_offset, path.c_str(), print_bytes);

    if (!CreateDirectoryW(dest.c_str(), nullptr)) return false;
    UniqueHandle dir(CreateFileW(dest.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    DWORD returned{};
    if (dir.valid() && DeviceIoControl(dir.get(), FSCTL_SET_REPARSE_POINT, buffer.data(),
                                       static_cast<DWORD>(size), nullptr, 0, &returned, nullptr)) return true;
    dir.reset();
    RemoveDirectoryW(dest.c_str());
    return false;
}

bool write_alsoft_ini(const fs::path& ini_path, const std::wstring& pipe_name) {
    std::string utf8_pipe;
    const int needed = WideCharToMultiByte(CP_UTF8, 0, pipe_name.data(), static_cast<int>(pipe_name.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return false;
    utf8_pipe.resize(static_cast<std::size_t>(needed));
    WideCharToMultiByte(CP_UTF8, 0, pipe_name.data(), static_cast<int>(pipe_name.size()),
                        utf8_pipe.data(), needed, nullptr, nullptr);

    std::ofstream out(ini_path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "[general]\n"
        << "drivers=wave\n"
        << "frequency=44100\n"
        << "channels=stereo\n"
        << "sample-type=int16\n"
        << "period_size=256\n"
        << "periods=3\n"
        << "[wave]\n"
        << "file=" << utf8_pipe << "\n";
    return out.good();
}

struct EnvLess {
    bool operator()(const std::wstring& left, const std::wstring& right) const {
        return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    }
};

std::vector<wchar_t> environment(const fs::path& icd, const fs::path& alsoft_ini, MachineType machine) {
    std::map<std::wstring, std::wstring, EnvLess> variables;
    auto* inherited = GetEnvironmentStringsW();
    if (!inherited) return {};
    for (const wchar_t* p = inherited; *p;) {
        const std::wstring entry(p);
        p += entry.size() + 1;
        const auto split = entry.find(L'=', 1); // Drive-current-directory names start with '='.
        if (split != entry.npos) variables[entry.substr(0, split)] = entry.substr(split + 1);
    }
    FreeEnvironmentStringsW(inherited);
    variables[L"VK_DRIVER_FILES"] = icd.native();
    variables[L"VK_ICD_FILENAMES"] = icd.native();
    variables[L"VK_LOADER_LAYERS_DISABLE"] = L"~all~";
    if (machine == MachineType::x86) variables[L"LP_NUM_THREADS"] = L"0";
    variables[L"DXVK_CONFIG"] =
        L"dxvk.numCompilerThreads = 1; "
        L"d3d9.maxFrameLatency = 1; "
        L"dxgi.maxFrameLatency = 1; "
        L"dxvk.enableDescriptorHeap = False; "
        L"dxvk.enableDescriptorBuffer = False";
    variables[L"DXVK_LOG_LEVEL"] = L"none";
    variables[L"DXVK_STATE_CACHE"] = L"0";
    variables[L"GALLIUM_DRIVER"] = L"llvmpipe";
    variables[L"ALSOFT_CONF"] = alsoft_ini.native();
    variables[L"ALSOFT_LOGLEVEL"] = L"0";
    variables[L"DSOAL_LOGLEVEL"] = L"0";
    std::vector<wchar_t> block;
    for (const auto& [key, value] : variables) {
        block.insert(block.end(), key.begin(), key.end());
        block.push_back(L'=');
        block.insert(block.end(), value.c_str(), value.c_str() + value.size() + 1);
    }
    block.push_back(0);
    return block;
}
} // namespace

LaunchResult launch_with_software_renderer(const fs::path& exe_path, const fs::path& controller_dir,
                                           std::stop_token stop) try {
    const auto exe = fs::canonical(exe_path);
    const auto machine = pe_machine(exe);
    if (machine == MachineType::unknown) return {.error = ErrorCode::architecture_unsupported};
    const auto arch = machine == MachineType::x86 ? L"x86" : L"x64";
    const auto runtime = fs::absolute(controller_dir) / L"runtime";
    const auto dxvk = runtime / L"dxvk" / arch;
    const auto mesa = runtime / L"mesa" / arch;
    const auto dsoal = runtime / L"dsoal" / arch;
    const auto icd = mesa / (machine == MachineType::x86 ? L"lvp_icd.i686.json" : L"lvp_icd.x86_64.json");
    if (!fs::is_regular_file(dxvk / L"d3d9.dll") || !fs::is_regular_file(mesa / L"vulkan_lvp.dll") ||
        !fs::is_regular_file(icd) || !fs::is_regular_file(dsoal / L"dsound.dll") ||
        !fs::is_regular_file(dsoal / L"dsoal-aldrv.dll")) return {.error = ErrorCode::runtime_missing};

    const auto game = exe.parent_path();
    const auto shadow = shadow_path(exe);
    if (shadow.empty()) return {.error = ErrorCode::launch_failed};
    // Never stage through a junction into the original game tree.
    for (auto parent = fs::weakly_canonical(shadow); ; parent = parent.parent_path()) {
        if (!_wcsicmp(parent.c_str(), game.c_str())) return {.error = ErrorCode::launch_failed};
        if (parent == parent.root_path()) break;
    }
    fs::create_directories(shadow);
    for (const auto dll : dxvk_names) {
        const auto src = dxvk / dll;
        const auto dst = shadow / dll;
        if (fs::is_regular_file(src) ? !stage_file(src, dst, false) :
                                      !unlink_entry(dst, GetFileAttributesW(dst.c_str())))
            return {.error = ErrorCode::launch_failed};
    }
    for (const auto dll : dsoal_names) {
        if (!stage_file(dsoal / dll, shadow / dll, false)) return {.error = ErrorCode::launch_failed};
    }
    const auto gl = mesa / L"opengl32.dll";
    const auto dst_gl = shadow / gl.filename();
    if (fs::is_regular_file(gl) ? !stage_file(gl, dst_gl, false) :
                                  !unlink_entry(dst_gl, GetFileAttributesW(dst_gl.c_str())))
        return {.error = ErrorCode::launch_failed};
    for (const auto& entry : fs::directory_iterator(game)) {
        if (stop.stop_requested()) return {.error = ErrorCode::launch_failed};
        const auto name = entry.path().filename();
        if (renderer_name(name)) continue;
        const auto dest = shadow / name;
        if (entry.is_directory()) {
            if (!stage_junction(entry.path(), dest)) return {.error = ErrorCode::launch_failed};
        } else if (entry.is_regular_file()) {
            const bool is_main_exe = _wcsicmp(name.c_str(), exe.filename().c_str()) == 0;
            if (!stage_file(entry.path(), dest, true, is_main_exe)) return {.error = ErrorCode::launch_failed};
        }
    }

    const auto pipe_name = L"\\\\.\\pipe\\TimeTransle.Audio." + std::to_wstring(GetCurrentProcessId()) +
                           L"." + std::to_wstring(++next_audio_pipe);
    const auto alsoft_ini = shadow / L"alsoft.ini";
    if (!write_alsoft_ini(alsoft_ini, pipe_name)) return {.error = ErrorCode::launch_failed};

    auto env = environment(icd, alsoft_ini, machine);
    if (env.empty()) return {.error = ErrorCode::launch_failed};
    const auto staged_exe = shadow / exe.filename();
    auto args = L"\"" + staged_exe.native() + L"\"";
    STARTUPINFOW startup{.cb = sizeof(STARTUPINFOW)};
    PROCESS_INFORMATION info{};
    if (stop.stop_requested()) return {.error = ErrorCode::launch_failed};
    if (!CreateProcessW(staged_exe.c_str(), args.data(), nullptr, nullptr, FALSE,
                        CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED,
                        env.data(), game.c_str(), &startup, &info)) return {.error = ErrorCode::launch_failed};
    UniqueHandle process(info.hProcess), thread(info.hThread);
    auto target = query_process(info.dwProcessId);
    if (!target || stop.stop_requested()) {
        TerminateProcess(process.get(), 1);
        return {.error = ErrorCode::launch_failed};
    }
    return {ErrorCode::ok, std::move(target), std::move(thread), info.dwThreadId, pipe_name};
} catch (const fs::filesystem_error&) {
    return {.error = ErrorCode::launch_failed};
}
} // namespace timetransle::controller
