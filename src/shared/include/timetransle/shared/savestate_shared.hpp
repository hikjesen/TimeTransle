#pragma once

#include "timetransle/shared/ipc_protocol.hpp"

#include <intrin.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace timetransle {

inline constexpr std::uint32_t savestate_shared_version = 7;
inline constexpr std::uint32_t pin_state_empty = 0;
inline constexpr std::uint32_t pin_state_live = 1;
inline constexpr std::uint32_t pin_state_parked = 2;

inline constexpr std::uint32_t dib_kind_bitmap = 1;
inline constexpr std::uint32_t dib_kind_dc = 2;
inline constexpr LONG dib_delete_live = 0;
inline constexpr LONG dib_delete_deferred = 1;
inline constexpr LONG dib_delete_reclaim = 2;
inline constexpr LONG dib_delete_claiming = 3;

inline constexpr std::size_t pin_table_capacity = 16384;
inline constexpr std::size_t alloc_track_capacity = 65536;
inline constexpr std::size_t thread_domain_capacity = 4096;
inline constexpr std::size_t dib_ledger_capacity = 128;
inline constexpr std::size_t rb_segment_capacity = 2048;
inline constexpr std::size_t rb_private_heap_capacity = 128;
inline constexpr std::size_t file_ledger_capacity = 128;

inline constexpr LONG file_state_empty = 0;
inline constexpr LONG file_state_claiming = 1;
inline constexpr LONG file_state_live = 2;
inline constexpr LONG file_state_deferred = 3;
inline constexpr LONG file_state_reclaim = 4;
inline constexpr LONG thread_domain_tombstone = -1;

inline constexpr LONG64 alloc_track_empty = 0;
inline constexpr LONG64 alloc_track_tombstone = 1;
inline constexpr LONG64 alloc_track_claiming = 2;

struct RbSegmentEntry {
    volatile LONG64 base;
    std::uint64_t end;
};

struct FileLedgerEntry {
    volatile LONG64 handle;
    std::uint64_t generation;
    volatile LONG slot_mask;
    volatile LONG state;
};

struct PinEntry {
    std::uint64_t base;
    std::uint64_t size;
    std::uint32_t slot_mask;
    volatile LONG state;
};

struct AllocTrackEntry {
    volatile LONG64 base;
    std::uint64_t size;
};

struct ThreadDomainEntry {
    volatile LONG tid;
    volatile LONG domain;
    volatile LONG parked;
};

struct DibLedgerEntry {
    volatile LONG64 hbitmap;  // HBITMAP (dib_kind_bitmap) or HDC (dib_kind_dc)
    std::uint64_t bits;
    std::uint64_t size;
    std::uint32_t kind;
    volatile LONG slot_mask;
    volatile LONG delete_state;
    std::uint32_t reserved;
};

struct SavestateSharedState {
    std::uint32_t version;
    std::uint32_t main_tid;
    volatile LONG health_flags;
    volatile LONG present_gate_closing;
    volatile LONG in_flight_blt;
    volatile LONG dib_generation;
    std::uint64_t rollback_heap_handle;
    volatile LONG pin_count;
    volatile LONG alloc_live_count;
    volatile LONG64 pending_audio_qpc;
    volatile LONG pending_audio_restore;
    volatile LONG dsoal_active;
    volatile LONG park_threads;
    volatile LONG park_result;  // 0 ready, 1 renderer drain failed, 2 blit gate timed out
    volatile LONG health_diag_flag;
    volatile LONG health_diag_tid;
    std::uint64_t health_diag_size;
    wchar_t health_diag_module[128];
    volatile LONG live_heap_count;
    std::uint64_t live_heaps[256];
    PinEntry pin_entries[pin_table_capacity];
    AllocTrackEntry alloc_entries[alloc_track_capacity];
    ThreadDomainEntry thread_domains[thread_domain_capacity];
    DibLedgerEntry dib_entries[dib_ledger_capacity];
    volatile LONG barrier_req_gen;
    volatile LONG barrier_ack_gen;
    volatile LONG barrier_done_gen;
    volatile LONG rb_segment_count;
    RbSegmentEntry rb_segments[rb_segment_capacity];
    volatile LONG64 rb_private_heaps[rb_private_heap_capacity];
    volatile LONG64 file_next_gen;
    volatile LONG file_live_count;
    FileLedgerEntry file_entries[file_ledger_capacity];
};

static_assert(std::is_trivially_copyable_v<PinEntry>);
static_assert(std::is_trivially_copyable_v<AllocTrackEntry>);
static_assert(std::is_trivially_copyable_v<ThreadDomainEntry>);
static_assert(std::is_trivially_copyable_v<DibLedgerEntry>);
static_assert(std::is_trivially_copyable_v<SavestateSharedState>);
static_assert(sizeof(PinEntry) == 24);
static_assert(sizeof(AllocTrackEntry) == 16);
static_assert(sizeof(ThreadDomainEntry) == 12);
static_assert(sizeof(DibLedgerEntry) == 40);
static_assert(offsetof(SavestateSharedState, pending_audio_qpc) == 40);
static_assert(offsetof(SavestateSharedState, park_threads) == 56);
static_assert(offsetof(SavestateSharedState, pin_entries) == 2392);
static_assert(sizeof(RbSegmentEntry) == 16);
static_assert(sizeof(FileLedgerEntry) == 24);
static_assert(alignof(SavestateSharedState) == 8);
static_assert(offsetof(SavestateSharedState, barrier_req_gen) == 1498456);
static_assert(offsetof(SavestateSharedState, rb_segments) == 1498472);
static_assert(offsetof(SavestateSharedState, rb_private_heaps) == 1531240);
static_assert(offsetof(SavestateSharedState, file_next_gen) == 1532264);
static_assert(offsetof(SavestateSharedState, file_entries) == 1532280);
static_assert(sizeof(SavestateSharedState) == 1535352);

[[nodiscard]] inline std::size_t hash_u64_index(std::uint64_t key, std::size_t mask) noexcept {
    key ^= key >> 33;
    key *= 0xff51afd7ed558ccdULL;
    key ^= key >> 33;
    key *= 0xc4ceb9fe1a85ec53ULL;
    key ^= key >> 33;
    return static_cast<std::size_t>(key) & mask;
}

inline void shared_set_health_flag(SavestateSharedState* state, std::uint32_t flag) noexcept {
    if (state) InterlockedOr(&state->health_flags, static_cast<LONG>(flag));
}

[[nodiscard]] inline std::uint32_t shared_get_health_flags(const SavestateSharedState* state) noexcept {
    if (!state) return 0;
    return static_cast<std::uint32_t>(
        InterlockedCompareExchange(const_cast<volatile LONG*>(&state->health_flags), 0, 0));
}

// Target calls this from hooked NtFreeVirtualMemory. Controller only mutates pin_count/base/size/slot_mask
// while all target threads are suspended.
[[nodiscard]] inline PinEntry* pin_table_find(SavestateSharedState* state, std::uint64_t base) noexcept {
    if (!state || base == 0) return nullptr;
    const LONG count = InterlockedCompareExchange(&state->pin_count, 0, 0);
    if (count <= 0 || count > static_cast<LONG>(pin_table_capacity)) return nullptr;
    LONG lo = 0;
    LONG hi = count;
    while (lo < hi) {
        const LONG mid = lo + (hi - lo) / 2;
        const std::uint64_t cur = state->pin_entries[mid].base;
        if (cur < base) lo = mid + 1;
        else hi = mid;
    }
    if (lo < count && state->pin_entries[lo].base == base) return &state->pin_entries[lo];
    return nullptr;
}

inline bool alloc_track_insert(SavestateSharedState* state, std::uint64_t base, std::uint64_t size) noexcept {
    if (!state || base <= 2 || (base & 1)) return false;
    constexpr std::size_t mask = alloc_track_capacity - 1;
    const std::size_t start = hash_u64_index(base, mask);
    const auto key = static_cast<LONG64>(base);
    for (int attempt = 0; attempt < 4; ++attempt) {
        AllocTrackEntry* target{};
        LONG64 expected = alloc_track_tombstone;
        for (std::size_t step = 0; step < 128; ++step) {
            auto& slot = state->alloc_entries[(start + step) & mask];
            const auto cur = _InterlockedCompareExchange64(&slot.base, 0, 0);
            if (cur == alloc_track_claiming) {
                // A concurrent publisher may be inserting the same base.
                target = nullptr;
                YieldProcessor();
                break;
            }
            if (cur == key || cur == (key | 1)) {
                target = &slot;
                expected = cur;
                break;
            }
            if (!target && (cur == alloc_track_tombstone || cur == alloc_track_empty)) {
                target = &slot;
                expected = cur;
            }
            if (cur == alloc_track_empty) break;
        }
        if (!target || _InterlockedCompareExchange64(&target->base, alloc_track_claiming, expected) != expected)
            continue;
        target->size = size;
        InterlockedExchange64(&target->base, key);
        if (expected <= alloc_track_tombstone) InterlockedIncrement(&state->alloc_live_count);
        return true;
    }
    shared_set_health_flag(state, health_alloc_track_overflow);
    return false;
}

[[nodiscard]] inline const AllocTrackEntry* alloc_track_find(const SavestateSharedState* state,
                                                             std::uint64_t base) noexcept {
    if (!state || base <= 2 || (base & 1)) return nullptr;
    constexpr std::size_t mask = alloc_track_capacity - 1;
    const std::size_t start = hash_u64_index(base, mask);
    constexpr std::size_t max_probes = 128;

    for (std::size_t step = 0; step < max_probes; ++step) {
        const std::size_t idx = (start + step) & mask;
        const auto& slot = state->alloc_entries[idx];
        const auto cur = _InterlockedCompareExchange64(const_cast<volatile LONG64*>(&slot.base), 0, 0);
        if (cur == alloc_track_empty) break;
        if (cur == alloc_track_claiming || (cur & 1)) continue;
        if (cur == static_cast<LONG64>(base)) return &slot;
    }
    return nullptr;
}

inline AllocTrackEntry* alloc_track_begin_free(SavestateSharedState* state, std::uint64_t base) noexcept {
    auto* slot = const_cast<AllocTrackEntry*>(alloc_track_find(state, base));
    const auto key = static_cast<LONG64>(base);
    return slot && _InterlockedCompareExchange64(&slot->base, key | 1, key) == key ? slot : nullptr;
}

inline void alloc_track_finish_free(SavestateSharedState* state, AllocTrackEntry* slot,
                                    std::uint64_t base, bool succeeded) noexcept {
    if (!slot) return;
    const auto key = static_cast<LONG64>(base);
    const auto retiring = key | 1;
    if (!succeeded) {
        _InterlockedCompareExchange64(&slot->base, key, retiring);
    } else if (_InterlockedCompareExchange64(&slot->base, alloc_track_claiming, retiring) == retiring) {
        // Clear size before making the tombstone available to another allocation.
        slot->size = 0;
        InterlockedDecrement(&state->alloc_live_count);
        InterlockedExchange64(&slot->base, alloc_track_tombstone);
    }
}

inline void alloc_track_erase(SavestateSharedState* state, std::uint64_t base) noexcept {
    alloc_track_finish_free(state, alloc_track_begin_free(state, base), base, true);
}

inline bool thread_domain_register(SavestateSharedState* state, std::uint32_t tid, ThreadDomain domain) noexcept {
    if (!state || !tid || domain == ThreadDomain::unknown) return false;
    constexpr std::size_t mask = thread_domain_capacity - 1;
    const std::size_t start = hash_u64_index(tid, mask);
    const LONG key = static_cast<LONG>(tid);
    for (int attempt = 0; attempt < 4; ++attempt) {
        ThreadDomainEntry* target{};
        LONG expected = thread_domain_tombstone;
        for (std::size_t step = 0; step < 128; ++step) {
            auto& slot = state->thread_domains[(start + step) & mask];
            const LONG cur = InterlockedCompareExchange(&slot.tid, 0, 0);
            // Detach clears domain last. Do not reuse a slot while it is still being erased.
            if (cur == thread_domain_tombstone && InterlockedCompareExchange(&slot.domain, 0, 0)) continue;
            if (cur == key || (!target && (cur == thread_domain_tombstone || !cur))) {
                target = &slot;
                expected = cur;
            }
            if (!cur || cur == key) break;
        }
        if (!target) return false;
        if (InterlockedCompareExchange(&target->tid, key, expected) != expected) continue;
        InterlockedExchange(&target->parked, 0);
        InterlockedExchange(&target->domain, static_cast<LONG>(domain));
        return true;
    }
    return false;
}

[[nodiscard]] inline const ThreadDomainEntry* thread_domain_find(const SavestateSharedState* state,
                                                                 std::uint32_t tid) noexcept {
    if (!state || tid == 0) return nullptr;
    constexpr std::size_t mask = thread_domain_capacity - 1;
    const std::size_t start = hash_u64_index(tid, mask);
    const LONG key = static_cast<LONG>(tid);
    for (std::size_t step = 0; step < 128; ++step) {
        const std::size_t idx = (start + step) & mask;
        const auto& slot = state->thread_domains[idx];
        const LONG cur = InterlockedCompareExchange(const_cast<volatile LONG*>(&slot.tid), 0, 0);
        if (cur == 0) break;
        if (cur == thread_domain_tombstone) continue;
        if (cur == key) return &slot;
    }
    return nullptr;
}

inline bool thread_domain_set(SavestateSharedState* state, std::uint32_t tid, ThreadDomain domain) noexcept {
    if (domain == ThreadDomain::unknown) return false;
    auto* slot = const_cast<ThreadDomainEntry*>(thread_domain_find(state, tid));
    if (!slot) return thread_domain_register(state, tid, domain);
    InterlockedExchange(&slot->domain, static_cast<LONG>(domain));
    return true;
}

inline void thread_domain_erase(SavestateSharedState* state, std::uint32_t tid) noexcept {
    auto* slot = const_cast<ThreadDomainEntry*>(thread_domain_find(state, tid));
    const LONG key = static_cast<LONG>(tid);
    if (slot && InterlockedCompareExchange(&slot->tid, thread_domain_tombstone, key) == key) {
        InterlockedExchange(&slot->parked, 0);
        InterlockedExchange(&slot->domain, 0);
    }
}

[[nodiscard]] inline ThreadDomain thread_domain_get(const SavestateSharedState* state, std::uint32_t tid) noexcept {
    const auto* slot = thread_domain_find(state, tid);
    if (!slot) return ThreadDomain::unknown;
    return static_cast<ThreadDomain>(InterlockedCompareExchange(const_cast<volatile LONG*>(&slot->domain), 0, 0));
}

inline void thread_domain_set_parked(SavestateSharedState* state, std::uint32_t tid, LONG parked) noexcept {
    const auto* slot = thread_domain_find(state, tid);
    if (!slot && parked && thread_domain_set(state, tid, ThreadDomain::rollback))
        slot = thread_domain_find(state, tid);
    if (slot) InterlockedExchange(const_cast<volatile LONG*>(&slot->parked), parked);
}

[[nodiscard]] inline bool thread_domain_is_parked(const SavestateSharedState* state, std::uint32_t tid) noexcept {
    const auto* slot = thread_domain_find(state, tid);
    return slot && InterlockedCompareExchange(const_cast<volatile LONG*>(&slot->parked), 0, 0) == 1;
}

inline bool file_ledger_add(SavestateSharedState* state, std::uint64_t handle) noexcept {
    if (!state || !handle) return false;
    for (auto& slot : state->file_entries) {
        if (InterlockedCompareExchange(&slot.state, file_state_claiming, file_state_empty) != file_state_empty)
            continue;
        slot.generation = static_cast<std::uint64_t>(InterlockedIncrement64(&state->file_next_gen));
        InterlockedExchange(&slot.slot_mask, 0);
        InterlockedExchange64(&slot.handle, static_cast<LONG64>(handle));
        InterlockedIncrement(&state->file_live_count);
        InterlockedExchange(&slot.state, file_state_live);
        return true;
    }
    return false;
}

inline FileLedgerEntry* file_ledger_find(SavestateSharedState* state, std::uint64_t handle) noexcept {
    if (!state || !handle) return nullptr;
    for (auto& slot : state->file_entries) {
        if (InterlockedCompareExchange(&slot.state, 0, 0) >= file_state_live &&
            _InterlockedCompareExchange64(&slot.handle, 0, 0) == static_cast<LONG64>(handle)) return &slot;
    }
    return nullptr;
}

inline bool dib_ledger_add(SavestateSharedState* state, std::uint64_t hbitmap, std::uint64_t bits,
                           std::uint64_t size, std::uint32_t kind = dib_kind_bitmap) noexcept {
    if (!state || hbitmap <= 1) return false;
    for (auto& slot : state->dib_entries) {
        if (_InterlockedCompareExchange64(&slot.hbitmap, 1, 0) != 0) continue;
        slot.bits = bits;
        slot.size = size;
        slot.kind = kind;
        InterlockedExchange(&slot.slot_mask, 0);
        InterlockedExchange(&slot.delete_state, dib_delete_live);
        InterlockedExchange64(&slot.hbitmap, static_cast<LONG64>(hbitmap));
        InterlockedIncrement(&state->dib_generation);
        return true;
    }
    return false;
}

enum class DibDeleteResult { not_found, deferred, claimed };

inline DibDeleteResult dib_ledger_begin_delete(SavestateSharedState* state, std::uint64_t hbitmap,
                                               std::uint32_t kind, std::size_t& slot_index) noexcept {
    if (!state || hbitmap <= 1) return DibDeleteResult::not_found;
    for (std::size_t i = 0; i < dib_ledger_capacity; ++i) {
        auto& slot = state->dib_entries[i];
        if (_InterlockedCompareExchange64(&slot.hbitmap, 0, 0) != static_cast<LONG64>(hbitmap) ||
            slot.kind != kind) continue;
        const bool pinned = InterlockedCompareExchange(&slot.slot_mask, 0, 0) != 0;
        const LONG next = pinned ? dib_delete_deferred : dib_delete_claiming;
        if (InterlockedCompareExchange(&slot.delete_state, next, dib_delete_live) != dib_delete_live)
            return DibDeleteResult::deferred;
        if (pinned) {
            InterlockedIncrement(&state->dib_generation);
            return DibDeleteResult::deferred;
        }
        slot_index = i;
        return DibDeleteResult::claimed;
    }
    return DibDeleteResult::not_found;
}

inline void dib_ledger_finish_delete(SavestateSharedState* state, std::size_t slot_index, bool succeeded,
                                     LONG on_failure = dib_delete_live) noexcept {
    auto& slot = state->dib_entries[slot_index];
    if (!succeeded) {
        InterlockedExchange(&slot.delete_state, on_failure);
        return;
    }
    slot.bits = slot.size = 0;
    slot.kind = 0;
    InterlockedExchange(&slot.slot_mask, 0);
    InterlockedExchange(&slot.delete_state, dib_delete_live);
    InterlockedExchange64(&slot.hbitmap, 0);
    InterlockedIncrement(&state->dib_generation);
}

}  // namespace timetransle
