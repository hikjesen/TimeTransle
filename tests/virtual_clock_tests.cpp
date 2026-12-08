#include "check.hpp"
#include "timetransle/shared/virtual_clock.hpp"

#include <limits>

using namespace timetransle;

int main() {
    constexpr ClockOrigins origin{123, 100'000, 11, 22, 33, 444};
    auto now = origin.qpc;
    VirtualClock clock(origin, [](void* p) noexcept { return *static_cast<std::int64_t*>(p); }, &now);
    auto matches = [&](std::uint32_t ms) {
        const auto r = clock.read_all();
        return r.qpc == origin.qpc + 100LL * ms && r.qpc == clock.read_qpc() &&
               r.tick64 == origin.tick64 + ms && r.tick64 == clock.read_tick64() &&
               r.tick32 == origin.tick32 + ms && r.tick32 == clock.read_tick32() &&
               r.time_get_time == origin.time_get_time + ms && r.time_get_time == clock.read_time_get_time() &&
               r.file_time_100ns == origin.file_time_100ns + 10'000ULL * ms &&
               r.file_time_100ns == clock.read_file_time_100ns();
    };
    std::uint32_t elapsed = 0;
    for (double speed : {0.05, 0.5, 1.0, 4.0, 8.0}) {
        CHECK(clock.set_speed(speed));
        CHECK(matches(elapsed));
        now += 100'000;
        elapsed += static_cast<std::uint32_t>(speed * 1000);
        CHECK(matches(elapsed));
    }
    for (double invalid : {std::numeric_limits<double>::quiet_NaN(), 0.01, 10.0}) {
        CHECK(!clock.set_speed(invalid));
        CHECK(clock.state().speed == 8.0);
    }
    const auto epoch = clock.state().step_epoch;
    CHECK(!clock.step_ms(100));
    CHECK(clock.state().step_epoch == epoch);
    CHECK(clock.set_paused(true));
    now += 100'000;
    CHECK(matches(elapsed));
    CHECK(clock.step_ms(100));
    CHECK(clock.state().step_epoch == epoch + 1);
    elapsed += 100;
    now += 100'000;
    CHECK(matches(elapsed));
    CHECK(clock.reset());
    CHECK(clock.state().speed == 1.0 && !clock.state().paused);
    CHECK(matches(elapsed));
    now += 100'000;
    CHECK(matches(elapsed + 1000));

    const auto saved_qpc = clock.read_qpc();
    CHECK(clock.set_speed(2.0));
    now += 50'000;
    CHECK(matches(elapsed + 2000));
    CHECK(clock.restore_virtual_qpc(saved_qpc));
    CHECK(matches(elapsed + 1000));
    CHECK(clock.state().speed == 2.0 && !clock.state().paused);
    now += 25'000;
    CHECK(matches(elapsed + 1500));

    CHECK(clock.set_paused(true));
    CHECK(clock.restore_virtual_qpc(saved_qpc));
    now += 25'000;
    CHECK(clock.state().paused && matches(elapsed + 1000));
}
