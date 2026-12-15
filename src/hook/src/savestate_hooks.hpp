#pragma once

#include "timetransle/shared/ipc_protocol.hpp"

namespace timetransle::hook::savestate {

using FreezeClocks = void (*)(bool) noexcept;
bool enable(decltype(&Sleep) real_sleep, decltype(&GetTickCount64) real_tick, FreezeClocks freeze) noexcept;
void maybe_park_if_requested() noexcept;
[[nodiscard]] bool is_rollback_thread() noexcept;
void disable() noexcept;
void on_thread_detach() noexcept;
void on_dll_loaded() noexcept;
[[nodiscard]] bool has_pending_audio_restore() noexcept;
bool consume_pending_audio_restore(std::int64_t& qpc) noexcept;
[[nodiscard]] bool is_enabled() noexcept;
[[nodiscard]] bool is_ready() noexcept;
[[nodiscard]] std::uint64_t cs_list_rva() noexcept;
[[nodiscard]] std::uint32_t health_flags() noexcept;
[[nodiscard]] std::uint64_t sys_heap_peak_bytes() noexcept;

}  // namespace timetransle::hook::savestate
