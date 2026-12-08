#pragma once

#include "timetransle/shared/ipc_protocol.hpp"

#include <atomic>

namespace timetransle {

using ReadRealQpc = std::int64_t (*)(void* context) noexcept;

struct ClockOrigins {
    std::int64_t qpc{};
    std::uint64_t qpc_frequency{};
    std::uint64_t tick64{};
    std::uint32_t tick32{};
    std::uint32_t time_get_time{};
    std::uint64_t file_time_100ns{};
};

struct ClockState {
    double speed{initial_speed};
    bool paused{};
    std::uint64_t step_epoch{};
    std::uint64_t revision{};
};

struct ClockReadings {
    std::int64_t qpc{};
    std::uint64_t tick64{};
    std::uint32_t tick32{};
    std::uint32_t time_get_time{};
    std::uint64_t file_time_100ns{};
};

class VirtualClock final {
public:
    VirtualClock(ClockOrigins origins, ReadRealQpc read, void* context = nullptr) noexcept;
    [[nodiscard]] bool is_ready() const noexcept { return ready_; }
    [[nodiscard]] static bool is_valid_speed(double speed) noexcept;
    [[nodiscard]] ClockState state() const noexcept;
    [[nodiscard]] ClockReadings read_all() const noexcept;
    [[nodiscard]] std::int64_t read_qpc() const noexcept;
    [[nodiscard]] std::uint64_t read_tick64() const noexcept;
    [[nodiscard]] std::uint32_t read_tick32() const noexcept;
    [[nodiscard]] std::uint32_t read_time_get_time() const noexcept;
    [[nodiscard]] std::uint64_t read_file_time_100ns() const noexcept;

    // One serialized writer owns all mutators.
    bool set_speed(double speed) noexcept;
    bool set_paused(bool paused) noexcept;
    bool step_ms(double ms) noexcept;
    bool restore_virtual_qpc(std::int64_t virtual_qpc) noexcept;
    bool reset() noexcept;

private:
    bool reanchor(double speed, bool paused) noexcept;
    std::int64_t project(std::int64_t now) const noexcept;
    std::uint64_t elapsed_units(std::int64_t qpc, std::uint64_t units) const noexcept;

    ClockOrigins origins_;
    ReadRealQpc read_;
    void* context_;
    bool ready_;
    std::atomic<std::uint64_t> sequence_{};
    std::atomic<std::int64_t> real_anchor_qpc_;
    std::atomic<std::int64_t> virtual_anchor_qpc_;
    std::atomic<double> speed_{initial_speed};
    std::atomic<bool> paused_{};
    std::atomic<std::uint64_t> step_epoch_{};
};

}  // namespace timetransle
