#include "nt_list_reconciler.hpp"
#include <algorithm>
#include <limits>

namespace timetransle::core {
namespace {
template<class T> T number(Bytes b) {
    std::uint64_t value=0;
    for(std::size_t i=0;i<sizeof(T);++i) value|=std::uint64_t(b[i])<<(8*i);
    return static_cast<T>(value);
}
template<class T> void append(Buffer& out,T v) {
    for(std::size_t i=0;i<sizeof(T);++i) out.push_back(static_cast<Byte>(v>>(8*i)));
}
template<class T> MemoryPatch field(Address address,T value) {
    MemoryPatch p{address,{}};
    append(p.bytes,value);
    return p;
}
template<class Word> bool read(const MemoryView& mem,Address a,std::span<Byte> bytes) {
    constexpr auto last=std::numeric_limits<Word>::max();
    return a && a<=last && bytes.size()-1<=last-a && mem.read(a,bytes);
}
template<class Word,class T> bool scalar(const MemoryView& mem,Address a,T& value) {
    std::array<Byte,sizeof(T)> bytes;
    if(!read<Word>(mem,a,bytes)) return false;
    value=number<T>(bytes);
    return true;
}
struct Node { Address address,next,prev; bool system; };
template<class Word> std::optional<std::vector<Node>> walk(const MemoryView& mem,Address head,unsigned limit) {
    std::vector<Node> ring;
    Address addr=head;
    for(unsigned i=0;i<limit;++i) {
        std::array<Byte,2*sizeof(Word)> bytes;
        if(!read<Word>(mem,addr,bytes)) return {};
        auto next=number<Word>(bytes), prev=number<Word>(Bytes(bytes).subspan(sizeof(Word)));
        if(!ring.empty() && prev!=ring.back().address) return {};
        ring.push_back({addr,next,prev,mem.in_ntdll(addr)});
        if(next==head) {
            if(prev==0 || ring.front().prev!=addr) return {};
            return ring;
        }
        addr=next;
    }
    return {};
}
template<class Word> void relink(const std::vector<Node>& kept,Patches& patches) {
    for(std::size_t i=0;i<kept.size();++i) {
        const auto& n=kept[i];
        const auto next=kept[(i+1)%kept.size()].address;
        const auto prev=kept[(i+kept.size()-1)%kept.size()].address;
        if(n.system && n.next==next && n.prev==prev) continue;
        auto patch=field(n.address,static_cast<Word>(next));
        append(patch.bytes,static_cast<Word>(prev));
        patches.push_back(std::move(patch));
    }
}
} // namespace

template<class Word> std::optional<Patches> capture_fls(const MemoryView& mem,
    std::span<const LiveThread> threads,TebOffsets offsets,unsigned limit) {
    std::set<Address> referenced, survivors;
    Patches patches;
    for(auto th:threads) {
        const auto largest=std::max({offsets.fls,offsets.tls,offsets.tls_expansion,offsets.flags});
        if(!th.teb || th.teb>std::numeric_limits<Word>::max()-largest) return {};
        Word node;
        if(!scalar<Word>(mem,th.teb+offsets.fls,node)) return {};
        if(node) referenced.insert(node);
        if(th.present_at_save) {
            if(node) survivors.insert(node);
        } else {
            // A transient alias must release its reference even when a survivor owns the same node.
            if(node) patches.push_back(field(th.teb+offsets.fls,Word(0)));
            patches.push_back(field(th.teb+offsets.tls,Word(0)));
            patches.push_back(field(th.teb+offsets.tls_expansion,Word(0)));
            std::uint16_t flags;
            if(!scalar<Word>(mem,th.teb+offsets.flags,flags)) return {};
            patches.push_back(field(th.teb+offsets.flags,static_cast<std::uint16_t>(flags|0x2000U)));
        }
    }
    if(referenced.empty()) return patches;
    auto ring=walk<Word>(mem,*referenced.begin(),limit);
    if(!ring) return {};
    bool sentinel=false;
    std::vector<Node> kept;
    for(auto n:*ring) {
        sentinel|=n.system;
        if(!referenced.erase(n.address) || n.system || survivors.contains(n.address)) kept.push_back(n);
    }
    if(!sentinel || !referenced.empty()) return {};
    relink<Word>(kept,patches);
    return patches;
}

template<class Word> std::optional<Owners> capture_cs_owners(const MemoryView& mem,Address head,unsigned limit) {
    auto ring=walk<Word>(mem,head,limit);
    if(!ring || !ring->front().system) return {};
    Owners owners;
    for(auto n:*ring) {
        if(n.address==head) continue;
        Word cs;
        if(n.address<2*sizeof(Word) || !scalar<Word>(mem,n.address-sizeof(Word),cs)) return {};
        owners.emplace(n.address,cs);
    }
    return owners;
}
template<class Word> std::optional<CsRepair> capture_cs_list(const MemoryView& mem,Address head,
                                                            const Owners& saved,unsigned limit) {
    auto ring=walk<Word>(mem,head,limit);
    if(!ring || !ring->front().system) return {};
    CsRepair result;
    for(auto [entry,cs]:saved) {
        if(entry<2*sizeof(Word)) return {};
        if(cs) result.unlinked_debug.emplace(cs,entry-2*sizeof(Word));
    }
    std::vector<Node> kept;
    for(const auto& n:*ring) {
        if(n.address==head) { kept.push_back(n); continue; }
        Word cs;
        if(n.address<2*sizeof(Word) || !scalar<Word>(mem,n.address-sizeof(Word),cs)) return {};
        auto it=saved.find(n.address);
        const bool same=it!=saved.end() && it->second==cs;
        if(same) result.unlinked_debug.erase(cs);
        if(n.system || same) kept.push_back(n);
        else if(cs && mem.in_system(cs)) {
            Word current;
            if(!scalar<Word>(mem,cs,current)) return {};
            if(current==n.address-2*sizeof(Word))
                result.patches.push_back(field(cs,std::numeric_limits<Word>::max()));
        }
    }
    relink<Word>(kept,result.patches);
    return result;
}
template<class Word> std::optional<MemoryPatch> clear_cs_debug_slist(const MemoryView& mem,Address address) {
    MemoryPatch p{address,Buffer(2*sizeof(Word))};
    if(!read<Word>(mem,address,p.bytes)) return {};
    if constexpr(sizeof(Word)==4) {
        std::fill_n(p.bytes.begin(),6,Byte(0)); // Next and Depth; preserve CpuId
    } else {
        const auto low=number<Word>(p.bytes), high=number<Word>(Bytes(p.bytes).subspan(8));
        p.bytes.clear();
        append(p.bytes,static_cast<Word>((low&~Word(0xffff))+(Word(2)<<16)));
        append(p.bytes,static_cast<Word>(high&15));
    }
    return p;
}
#define TT_INSTANTIATE(W) \
template std::optional<Patches> capture_fls<W>(const MemoryView&,std::span<const LiveThread>,TebOffsets,unsigned); \
template std::optional<Owners> capture_cs_owners<W>(const MemoryView&,Address,unsigned); \
template std::optional<CsRepair> capture_cs_list<W>(const MemoryView&,Address,const Owners&,unsigned); \
template std::optional<MemoryPatch> clear_cs_debug_slist<W>(const MemoryView&,Address);
TT_INSTANTIATE(std::uint32_t)
TT_INSTANTIATE(std::uint64_t)
#undef TT_INSTANTIATE
} // namespace timetransle::core
