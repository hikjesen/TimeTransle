#pragma once
#include "restore_planner.hpp"

namespace timetransle::core {
struct MemoryView {
    std::function<bool(Address,std::span<Byte>)> read;
    std::function<bool(Address)> in_ntdll, in_system; // in_system includes the private system heap
};
struct TebOffsets { unsigned fls,tls,tls_expansion,flags; };
struct LiveThread { Address teb; bool present_at_save; };
struct MemoryPatch { Address address; Buffer bytes; };
using Patches=std::vector<MemoryPatch>;
using Owners=std::map<Address,Address>;
struct CsRepair { Patches patches; Owners unlinked_debug; };

// Empty optional denotes an unreadable or inconsistent graph. No partial patch set escapes.
template<class Word> std::optional<Patches> capture_fls(const MemoryView&,std::span<const LiveThread>,
                                                         TebOffsets,unsigned limit=4096);
template<class Word> std::optional<Owners> capture_cs_owners(const MemoryView&,Address head,unsigned limit=65536);
template<class Word> std::optional<CsRepair> capture_cs_list(const MemoryView&,Address head,
                                                              const Owners&,unsigned limit=65536);
template<class Word> std::optional<MemoryPatch> clear_cs_debug_slist(const MemoryView&,Address);
} // namespace timetransle::core
