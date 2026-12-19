#pragma once
#include "snapshot_store.hpp"
#include <functional>
#include <map>

namespace timetransle::core {
struct Range { Address begin,end; }; // half-open
enum class State { Free, Reserved, Committed };
enum class Mapping { Private, Image, Mapped };
using Protection=std::uint32_t; // preserve PAGE_* low byte and modifiers
struct LiveRegion { Range range; Address allocation; State state; Mapping mapping; Protection protect; };
struct SavedRegion { Address address,allocation; Mapping mapping; Protection protect; Bytes data; };
struct Exclusions {
    std::set<Address> os_alloc_bases,live_sys_stacks;
    Range sys_heap{};
    std::vector<Range> system_modules;
};
enum class Action { Reserve,Commit,ProtectTempRW,CoalescedWrite,ClearUnlinkedDebugPtr,RestoreProtect,FlushICache };
struct Operation { Action action; Range range; Address allocation; Protection protect; };
enum class Skip { Excluded,OccupiedPrefix,Unqueried };
struct Skipped { Range range; Skip reason; };
struct RestorePlan {
    std::vector<Operation> operations;
    std::vector<Skipped> skipped;
    std::size_t dirty_pages{},write_calls{};
};
// Layout and saved regions are sorted and disjoint; OS protection boundaries are page aligned.
// equal returns false on a failed read. Execute only against the same parked memory layout.
RestorePlan plan_restore(std::span<const LiveRegion> live,std::span<const SavedRegion> saved,
    const std::map<Address,Address>& priv_alloc_spans,const Exclusions& exclusions,
    Address granularity,const std::function<bool(Address,Bytes)>& equal,
    const std::map<Address,Address>& unlinked_debug={},unsigned width=8);
} // namespace timetransle::core
