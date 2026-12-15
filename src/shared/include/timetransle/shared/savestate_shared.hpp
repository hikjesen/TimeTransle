#pragma once

#include "timetransle/shared/ipc_protocol.hpp"

#include <intrin.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace timetransle {

inline constexpr std::uint32_t savestate_shared_version = 6;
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
inline constexpr std::size_t dib_ledger_capacity = 64;

inline constexpr LONG64 alloc_track_empty = 0;
inline constexpr LONG64 alloc_track_tombstone = 1;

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
static_assert(sizeof(SavestateSharedState) == 1495896);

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
    if (!state || base <= 1) return false;
    constexpr std::size_t mask = alloc_track_capacity - 1;
    const std::size_t start = hash_u64_index(base, mask);
    std::size_t first_tombstone = alloc_track_capacity;
    constexpr std::size_t max_probes = 128;

    for (std::size_t step = 0; step < max_probes; ++step) {
        const std::size_t idx = (start + step) & mask;
        auto& slot = state->alloc_entries[idx];
        const LONG64 cur = _InterlockedCompareExchange64(&slot.base, 0, 0);
        if (cur == static_cast<LONG64>(base)) {
            slot.size = size;
            return true;
        }
        if (cur == alloc_track_tombstone) {
            if (first_tombstone == alloc_track_capacity) first_tombstone = idx;
            continue;
        }
        if (cur == alloc_track_empty) {
            const std::size_t target_idx = first_tombstone != alloc_track_capacity ? first_tombstone : idx;
            const LONG64 expected = first_tombstone != alloc_track_capacity ? alloc_track_tombstone : alloc_track_empty;
            auto& target = state->alloc_entries[target_idx];
            if (_InterlockedCompareExchange64(&target.base, static_cast<LONG64>(base), expected) == expected) {
                target.size = size;
                InterlockedIncrement(&state->alloc_live_count);
                return true;
            }
            // Retry current step on contention.
            --step;
            first_tombstone = alloc_track_capacity;
        }
    }
    shared_set_health_flag(state, health_alloc_track_overflow);
    return false;
}

[[nodiscard]] inline const AllocTrackEntry* alloc_track_find(const SavestateSharedState* state,
                                                             std::uint64_t base) noexcept {
    if (!state || base <= 1) return nullptr;
    constexpr std::size_t mask = alloc_track_capacity - 1;
    const std::size_t start = hash_u64_index(base, mask);
    constexpr std::size_t max_probes = 128;

    for (std::size_t step = 0; step < max_probes; ++step) {
        const std::size_t idx = (start + step) & mask;
        const auto& slot = state->alloc_entries[idx];
        const auto cur = _InterlockedCompareExchange64(const_cast<volatile LONG64*>(&slot.base), 0, 0);
        if (cur == alloc_track_empty) break;
        if (cur == static_cast<LONG64>(base)) return &slot;
    }
    return nullptr;
}

inline void alloc_track_erase(SavestateSharedState* state, std::uint64_t base) noexcept {
    auto* slot = const_cast<AllocTrackEntry*>(alloc_track_find(state, base));
    const auto key = static_cast<LONG64>(base);
    if (slot && _InterlockedCompareExchange64(&slot->base, alloc_track_tombstone, key) == key) {
        slot->size = 0;
        InterlockedDecrement(&state->alloc_live_count);
    }
}

inline bool thread_domain_set(SavestateSharedState* state, std::uint32_t tid, ThreadDomain domain) noexcept {
    if (!state || tid == 0 || domain == ThreadDomain::unknown) return false;
    constexpr std::size_t mask = thread_domain_capacity - 1;
    const std::size_t start = hash_u64_index(tid, mask);
    const LONG key = static_cast<LONG>(tid);
    const LONG val = static_cast<LONG>(domain);
    for (std::size_t step = 0; step < 128; ++step) {
        const std::size_t idx = (start + step) & mask;
        auto& slot = state->thread_domains[idx];
        const LONG cur = InterlockedCompareExchange(&slot.tid, 0, 0);
        if (cur == key) {
            InterlockedExchange(&slot.domain, val);
            return true;
        }
        if (cur == 0) {
            if (InterlockedCompareExchange(&slot.tid, key, 0) == 0) {
                InterlockedExchange(&slot.domain, val);
                return true;
            }
            --step;
        }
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
        if (cur == key) return &slot;
    }
    return nullptr;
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

inline bool dib_ledger_add(SavestateSharedState* state, std::uint64_t hbitmap, std::uint64_t bits,
                           std::uint64_t size, std::uint32_t kind = dib_kind_bitmap) noexcept {
    if (!state || hbitmap == 0) return false;
    for (std::size_t i = 0; i < dib_ledger_capacity; ++i) {
        auto& slot = state->dib_entries[i];
        const LONG64 cur = _InterlockedCompareExchange64(&slot.hbitmap, 0, 0);
        if (cur == static_cast<LONG64>(hbitmap)) {
            slot.bits = bits;
            slot.size = size;
            slot.kind = kind;
            InterlockedExchange(&slot.delete_state, dib_delete_live);
            InterlockedIncrement(&state->dib_generation);
            return true;
        }
        if (cur == 0) {
            if (_InterlockedCompareExchange64(&slot.hbitmap, static_cast<LONG64>(hbitmap), 0) == 0) {
                slot.bits = bits;
                slot.size = size;
                slot.kind = kind;
                InterlockedExchange(&slot.slot_mask, 0);
                InterlockedExchange(&slot.delete_state, dib_delete_live);
                InterlockedIncrement(&state->dib_generation);
                return true;
            }
        }
    }
    return false;
}

// Returns true if the caller may destroy the GDI handle immediately, or false if pinned (deferred).
inline bool dib_ledger_try_delete(SavestateSharedState* state, std::uint64_t hbitmap,
                                  std::uint32_t kind = dib_kind_bitmap) noexcept {
    if (!state || hbitmap == 0) return true;
    for (std::size_t i = 0; i < dib_ledger_capacity; ++i) {
        auto& slot = state->dib_entries[i];
        const LONG64 cur = _InterlockedCompareExchange64(&slot.hbitmap, 0, 0);
        if (cur == static_cast<LONG64>(hbitmap) && slot.kind == kind) {
            if (InterlockedCompareExchange(&slot.slot_mask, 0, 0) != 0) {
                InterlockedExchange(&slot.delete_state, dib_delete_deferred);
                InterlockedIncrement(&state->dib_generation);
                return false;
            }
            slot.bits = 0;
            slot.size = 0;
            slot.kind = 0;
            InterlockedExchange(&slot.delete_state, dib_delete_live);
            _InterlockedCompareExchange64(&slot.hbitmap, 0, cur);
            InterlockedIncrement(&state->dib_generation);
            return true;
        }
    }
    return true;
}

inline bool dib_ledger_remove(SavestateSharedState* state, std::uint64_t hbitmap) noexcept {
    if (!state || hbitmap == 0) return false;
    for (std::size_t i = 0; i < dib_ledger_capacity; ++i) {
        auto& slot = state->dib_entries[i];
        const LONG64 cur = _InterlockedCompareExchange64(&slot.hbitmap, 0, 0);
        if (cur == static_cast<LONG64>(hbitmap)) {
            slot.bits = 0;
            slot.size = 0;
            slot.kind = 0;
            InterlockedExchange(&slot.slot_mask, 0);
            InterlockedExchange(&slot.delete_state, dib_delete_live);
            _InterlockedCompareExchange64(&slot.hbitmap, 0, cur);
            InterlockedIncrement(&state->dib_generation);
            return true;
        }
    }
    return false;
}

}  // namespace timetransle
