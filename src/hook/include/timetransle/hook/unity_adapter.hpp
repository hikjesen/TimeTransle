#pragma once

#include "timetransle/shared/ipc_protocol.hpp"
#include <atomic>
#include <mutex>

namespace timetransle::hook {

using UnityTimeGetter = float(__cdecl*)();
using UnityTimeSetter = void(__cdecl*)(float);

struct UnityDiscovery {
    TargetRuntime runtime{TargetRuntime::generic};
    void* get_time_scale{};
    void* set_time_scale{};
    void* get_delta_time{};
    bool complete() const noexcept { return get_time_scale && set_time_scale && get_delta_time; }
};

UnityDiscovery discover_unity_runtime() noexcept;

class UnityAdapter final {
public:
    bool activate(TargetRuntime runtime, UnityTimeGetter get_ts, UnityTimeSetter set_ts,
                  UnityTimeGetter get_dt, std::uint64_t initial_revision) noexcept;
    void mark_degraded(TargetRuntime runtime) noexcept;
    bool is_active() const noexcept { return active_.load(); }
    void queue_state(double multiplier, bool paused, std::uint64_t revision) noexcept;
    void request_step(std::uint64_t revision) noexcept;
    void reset_to_normal(std::uint64_t revision) noexcept;
    void fill_status(StatusPacket& packet) noexcept;
    float get_time_scale() noexcept;
    void set_time_scale(float value) noexcept;
    float get_delta_time() noexcept;

private:
    void apply_scale() noexcept;

    std::mutex mutex_;
    std::atomic<bool> active_{};
    TargetRuntime runtime_{TargetRuntime::generic};
    EffectState effect_{EffectState::applied};
    UnityTimeGetter get_ts_{};
    UnityTimeSetter set_ts_{};
    UnityTimeGetter get_dt_{};
    float game_scale_{1.0F};
    bool scale_known_{};
    double multiplier_{initial_speed};
    bool desired_paused_{};
    bool stepping_active_{};
    std::uint64_t pending_step_frames_{};
    std::uint64_t desired_revision_{};
    std::uint64_t applied_revision_{};
};

}  // namespace timetransle::hook
