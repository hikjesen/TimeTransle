#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <bit>
#include <cstdint>
#include <iostream>
#include <string>

int main() {
    for (std::string line; std::getline(std::cin, line);) {
        if (line == "R") {
            LARGE_INTEGER qpc{}, frequency{};
            FILETIME ft{};
            QueryPerformanceCounter(&qpc);
            const auto tick = GetTickCount64();
            GetSystemTimePreciseAsFileTime(&ft);
            QueryPerformanceFrequency(&frequency);
            std::cout << qpc.QuadPart << ' ' << tick << ' '
                      << std::bit_cast<std::uint64_t>(ft) << ' '
                      << frequency.QuadPart << std::endl;
        } else if (line == "S") {
            Sleep(200);
            std::cout << "D" << std::endl;
        } else if (line == "Q") {
            return 0;
        } else {
            return 1;
        }
    }
    return 0;
}
