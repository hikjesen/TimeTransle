#include "check.hpp"
#include "timetransle/shared/injector_core.hpp"
#include "timetransle/shared/process_util.hpp"
#include "timetransle/shared/win_handle.hpp"

#include <array>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <sstream>

using namespace timetransle;
using Wall = std::chrono::steady_clock;

namespace {
struct Channel { UniqueHandle reader, writer; };

Channel channel() {
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE reader{}, writer{};
    CHECK(CreatePipe(&reader, &writer, &security, 0));
    return {UniqueHandle(reader), UniqueHandle(writer)};
}

std::filesystem::path self_dir() {
    std::array<wchar_t, 32'768> buf{};
    const auto len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    CHECK(len > 0 && len < buf.size());
    return std::filesystem::path{std::wstring_view{buf.data(), len}}.parent_path();
}

void send(HANDLE pipe, const std::string& line) {
    const auto command = line + "\n";
    CHECK(pipe_write_exact(pipe, command.data(), command.size()));
}

bool available(HANDLE pipe, DWORD bytes, DWORD timeout_ms) {
    const auto deadline = GetTickCount64() + timeout_ms;
    do {
        DWORD count{};
        CHECK(PeekNamedPipe(pipe, nullptr, 0, nullptr, &count, nullptr));
        if (count >= bytes) return true;
        Sleep(1);
    } while (GetTickCount64() < deadline);
    return false;
}

std::string response(HANDLE output) {
    std::string line;
    char c{};
    for (;;) {
        CHECK(available(output, 1, 3000));
        CHECK(pipe_read_exact(output, &c, 1));
        if (c == '\n') return line;
        if (c != '\r') line += c;
    }
}

UniqueHandle attach_target(DWORD pid, std::wstring_view arch, int session) {
    const auto name = L"\\\\.\\pipe\\TimeTransle-e2e-" + std::to_wstring(pid) +
                      L"-" + std::to_wstring(session);
    // The test child uses our token, including any sandbox restrictions.
    UniqueHandle pipe(CreateNamedPipeW(
        name.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 4096, 4096, 0, nullptr));
    CHECK(pipe.valid());

    const auto dir = self_dir();
    if (arch == L"x64") {
        CHECK(inject_hook_dll(pid, dir / L"TimeTransleHook64.dll", name) == ErrorCode::ok);
    } else {
        const auto helper = dir / L"TimeTransleInjector32.exe";
        auto args = L"\"" + helper.wstring() + L"\" " + std::to_wstring(pid) + L" " + name;
        STARTUPINFOW si{.cb = sizeof(STARTUPINFOW)};
        PROCESS_INFORMATION pi{};
        CHECK(CreateProcessW(helper.c_str(), args.data(), nullptr, nullptr, FALSE,
                             CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi));
        UniqueHandle proc(pi.hProcess), thr(pi.hThread);
        CHECK(WaitForSingleObject(proc.get(), 10'000) == WAIT_OBJECT_0);
        DWORD code{};
        CHECK(GetExitCodeProcess(proc.get(), &code) &&
              static_cast<ErrorCode>(code) == ErrorCode::ok);
    }

    const auto deadline = GetTickCount64() + 5000;
    while (!ConnectNamedPipe(pipe.get(), nullptr)) {
        const auto error = GetLastError();
        if (error == ERROR_PIPE_CONNECTED) break;
        CHECK(error == ERROR_PIPE_LISTENING && GetTickCount64() < deadline);
        Sleep(1);
    }
    return pipe;
}

StatusPacket command(HANDLE pipe, CommandOp op, double value = 0, DWORD flag = 0) {
    const CommandPacket request{ipc_magic, op, flag, 0, value};
    StatusPacket reply{};
    CHECK(pipe_write_exact(pipe, &request, sizeof(request)));
    CHECK(available(pipe, sizeof(reply), 3000));
    CHECK(pipe_read_exact(pipe, &reply, sizeof(reply)));
    CHECK(reply.magic == ipc_magic && reply.error == ErrorCode::ok);
    return reply;
}

struct Sample { std::int64_t qpc, tick, ft, frequency; };

Sample sample(HANDLE input, HANDLE output) {
    send(input, "R");
    std::istringstream line(response(output));
    Sample s{};
    CHECK(line >> s.qpc >> s.tick >> s.ft >> s.frequency);
    CHECK(s.frequency > 0);
    return s;
}

void check_delta(Sample a, Sample b, double low_ms, double high_ms) {
    CHECK(a.frequency == b.frequency);
    for (double ms : {static_cast<double>(b.qpc - a.qpc) * 1000 / static_cast<double>(a.frequency),
                      static_cast<double>(b.tick - a.tick),
                      static_cast<double>(b.ft - a.ft) / 10'000}) {
        if (ms < low_ms || ms > high_ms) {
            std::cerr << "Clock advanced " << ms << " ms, expected [" << low_ms << ", " << high_ms << "]\n";
            std::exit(EXIT_FAILURE);
        }
    }
}

double elapsed_ms(Wall::time_point start) {
    return std::chrono::duration<double, std::milli>(Wall::now() - start).count();
}
}

int wmain(int argc, wchar_t** argv) {
    CHECK(argc == 3);
    const std::wstring_view architecture(argv[2]);
    CHECK(architecture == L"x64" || architecture == L"x86");
    auto input = channel();
    auto output = channel();
    CHECK(SetHandleInformation(input.writer.get(), HANDLE_FLAG_INHERIT, 0));
    CHECK(SetHandleInformation(output.reader.get(), HANDLE_FLAG_INHERIT, 0));
    STARTUPINFOW startup{sizeof(STARTUPINFOW)};
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = input.reader.get();
    startup.hStdOutput = startup.hStdError = output.writer.get();
    PROCESS_INFORMATION child{};
    CHECK(CreateProcessW(argv[1], nullptr, nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                         nullptr, nullptr, &startup, &child));
    UniqueHandle process(child.hProcess);
    CloseHandle(child.hThread);
    input.reader.reset();
    output.writer.reset();
    const auto in = input.writer.get(), out = output.reader.get();

    // Ensure child process is initialized and responsive before attaching.
    (void)sample(in, out);

    CHECK(inspect_target_safety(child.dwProcessId) == ErrorCode::ok);
    BOOL wow64{};
    CHECK(IsWow64Process(process.get(), &wow64));
    CHECK((wow64 != FALSE) == (architecture == L"x86"));

    auto pipe = attach_target(child.dwProcessId, architecture, 1);
    auto check_rate = [&](double low, double high) {
        const auto a = sample(in, out);
        const auto start = Wall::now();
        Sleep(120);
        const auto b = sample(in, out);
        const auto wall = elapsed_ms(start);
        check_delta(a, b, low * wall, high * wall);
    };

    const auto fast = command(pipe.get(), CommandOp::set_speed, 4);
    check_rate(2.5, 5.5);

    const auto scaled = command(pipe.get(), CommandOp::set_sleep_scaling, 0, 1);
    const auto audio_ticks = scaled.audio_virtual_qpc - fast.audio_virtual_qpc;
    const auto game_ticks = scaled.virtual_qpc - fast.virtual_qpc;
    CHECK(audio_ticks > 0 && game_ticks > 3 * audio_ticks && game_ticks < 5 * audio_ticks);
    const auto start = Wall::now();
    send(in, "S");
    CHECK(response(out) == "D");
    CHECK(elapsed_ms(start) < 130);

    const auto paused = command(pipe.get(), CommandOp::set_paused, 0, 1);
    const auto frozen = sample(in, out);
    Sleep(60);
    check_delta(frozen, sample(in, out), 0, 0);
    send(in, "S");
    CHECK(!available(out, 1, 50));
    const auto stepped = command(pipe.get(), CommandOp::step_ms, 100);
    CHECK(stepped.audio_virtual_qpc == paused.audio_virtual_qpc);
    CHECK(response(out) == "D");
    check_delta(frozen, sample(in, out), 99, 101);

    // Abrupt disconnect must automatically recover target to 1x unpaused.
    pipe.reset();
    Sleep(60);
    check_rate(0.75, 1.25);

    // Re-attaching to the same still-running process must succeed cleanly.
    pipe = attach_target(child.dwProcessId, architecture, 2);
    command(pipe.get(), CommandOp::shutdown);
    send(in, "Q");
    CHECK(WaitForSingleObject(process.get(), 3000) == WAIT_OBJECT_0);
    DWORD code{};
    CHECK(GetExitCodeProcess(process.get(), &code) && code == 0);
    return 0;
}
