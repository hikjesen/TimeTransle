#pragma once

#include "timetransle/shared/ipc_protocol.hpp"

namespace timetransle::hook::savestate {

bool enable(void (WINAPI* real_sleep)(DWORD)) noexcept;
void disable() noexcept;
[[nodiscard]] bool is_enabled() noexcept;
[[nodiscard]] bool is_ready() noexcept;
[[nodiscard]] std::uint64_t cs_list_rva() noexcept;
[[nodiscard]] std::uint64_t cs_debug_slist_rva() noexcept;
[[nodiscard]] std::uint64_t sys_heap_base() noexcept;
[[nodiscard]] std::uint64_t sys_heap_size() noexcept;

}  // namespace timetransle::hook::savestate
