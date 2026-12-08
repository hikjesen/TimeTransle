#include "timetransle/shared/virtual_clock.hpp"

#include <algorithm>
#include <cmath>

namespace timetransle {

static_assert(std::atomic<std::int64_t>::is_always_lock_free &&
              std::atomic<std::uint64_t>::is_always_lock_free &&
              std::atomic<double>::is_always_lock_free);

VirtualClock::VirtualClock(ClockOrigins origins, ReadRealQpc read, void* context) noexcept
    : origins_(origins), read_(read), context_(context),
      ready_(read != nullptr && origins.qpc_frequency != 0),
      real_anchor_qpc_(origins.qpc), virtual_anchor_qpc_(origins.qpc) {}

bool VirtualClock::is_valid_speed(double speed) noexcept {
    return speed >= minimum_speed && speed <= maximum_speed;
}

ClockState VirtualClock::state() const noexcept {
    for (;;) {
        const auto seq = sequence_.load();
        if (seq & 1U) continue;
        ClockState snapshot{speed_.load(), paused_.load(), step_epoch_.load(), seq / 2};
        if (sequence_.load() == seq) return snapshot;
    }
}

std::int64_t VirtualClock::project(std::int64_t now) const noexcept {
    const auto anchor = virtual_anchor_qpc_.load();
    if (paused_.load()) return anchor;
    const auto elapsed = std::max<std::int64_t>(0, now - real_anchor_qpc_.load());
    return anchor + std::llround(static_cast<double>(elapsed) * speed_.load());
}

std::int64_t VirtualClock::read_qpc() const noexcept {
    if (!ready_) return origins_.qpc;
    for (;;) {
        const auto seq = sequence_.load();
        if (seq & 1U) continue;
        const auto qpc = project(read_(context_));
        if (sequence_.load() == seq) return qpc;
    }
}

std::uint64_t VirtualClock::elapsed_units(std::int64_t qpc, std::uint64_t units) const noexcept {
    if (!ready_ || qpc <= origins_.qpc) return 0;
    const auto elapsed = static_cast<std::uint64_t>(qpc - origins_.qpc);
    const auto freq = origins_.qpc_frequency;
    return (elapsed / freq) * units + static_cast<std::uint64_t>(
        static_cast<long double>(elapsed % freq) * units / freq);
}

ClockReadings VirtualClock::read_all() const noexcept {
    const auto qpc = read_qpc();
    const auto ms = elapsed_units(qpc, 1'000);
    return {qpc, origins_.tick64 + ms, origins_.tick32 + static_cast<std::uint32_t>(ms),
            origins_.time_get_time + static_cast<std::uint32_t>(ms),
            origins_.file_time_100ns + elapsed_units(qpc, 10'000'000)};
}

std::uint64_t VirtualClock::read_tick64() const noexcept {
    return origins_.tick64 + elapsed_units(read_qpc(), 1'000);
}

std::uint32_t VirtualClock::read_tick32() const noexcept {
    return origins_.tick32 + static_cast<std::uint32_t>(elapsed_units(read_qpc(), 1'000));
}

std::uint32_t VirtualClock::read_time_get_time() const noexcept {
    return origins_.time_get_time + static_cast<std::uint32_t>(elapsed_units(read_qpc(), 1'000));
}

std::uint64_t VirtualClock::read_file_time_100ns() const noexcept {
    return origins_.file_time_100ns + elapsed_units(read_qpc(), 10'000'000);
}

bool VirtualClock::reanchor(double speed, bool paused) noexcept {
    if (!ready_) return false;
    ++sequence_;
    const auto now = read_(context_);
    virtual_anchor_qpc_.store(project(now));
    real_anchor_qpc_.store(now);
    speed_.store(speed);
    paused_.store(paused);
    ++sequence_;
    return true;
}

bool VirtualClock::set_speed(double speed) noexcept {
    return is_valid_speed(speed) && reanchor(speed, paused_.load());
}

bool VirtualClock::set_paused(bool paused) noexcept {
    return reanchor(speed_.load(), paused);
}

bool VirtualClock::reset() noexcept {
    return reanchor(initial_speed, false);
}

bool VirtualClock::restore_virtual_qpc(std::int64_t virtual_qpc) noexcept {
    if (!ready_) return false;
    ++sequence_;
    real_anchor_qpc_.store(read_(context_));
    virtual_anchor_qpc_.store(virtual_qpc);
    ++sequence_;
    return true;
}

bool VirtualClock::step_ms(double ms) noexcept {
    if (!ready_ || !paused_.load() || !std::isfinite(ms) || ms <= 0 || ms > 10'000) return false;
    ++sequence_;
    virtual_anchor_qpc_ += std::llround(ms * static_cast<double>(origins_.qpc_frequency) / 1000.0);
    ++step_epoch_;
    ++sequence_;
    return true;
}

}  // namespace timetransle
