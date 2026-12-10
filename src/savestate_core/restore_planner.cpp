#include "restore_planner.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>

namespace timetransle::core {
namespace {
bool writable(Protection p) { return !(p&0x100U) && (p&0xccU)!=0; }
bool readable(Protection p) { return !(p&0x100U) && (p&0xeeU)!=0; }
bool executable(Protection p) { return (p&0xf0U)!=0; }
bool intersects(Range a,Range b) { return a.begin<b.end && b.begin<a.end && b.begin<b.end; }
Address round_up(Address a,Address mask) { return a>UINT64_MAX-mask?UINT64_MAX:(a+mask)&~mask; }
} // namespace

RestorePlan plan_restore(std::span<const LiveRegion> live,std::span<const SavedRegion> saved,
    const std::map<Address,Address>& spans,const Exclusions& ex,Address gran,
    const std::function<bool(Address,Bytes)>& equal,const std::map<Address,Address>& unlinked,unsigned width) {
    if(gran<page_size || (gran&(gran-1)) || (width!=4 && width!=8))
        throw std::invalid_argument("allocation granularity or pointer width");
    RestorePlan plan;
    std::array<std::vector<Operation>,7> phases;
    const auto emit=[&](Action a,Range r,Address alloc,Protection p=0) {
        auto& ops=phases[static_cast<std::size_t>(a)];
        if(!ops.empty() && ops.back().range.end==r.begin && ops.back().allocation==alloc &&
           ops.back().protect==p && a!=Action::Reserve && a!=Action::ClearUnlinkedDebugPtr) {
            ops.back().range.end=r.end;
        } else ops.push_back({a,r,alloc,p});
    };
    const auto skip=[&](Range r,Skip why) {
        if(!plan.skipped.empty() && plan.skipped.back().range.end==r.begin && plan.skipped.back().reason==why)
            plan.skipped.back().range.end=r.end;
        else plan.skipped.push_back({r,why});
    };
    // Accepted future reservations are visible to later saved regions.
    std::map<Address,Address> reservations;
    const auto locate=[&](Address a) {
        return std::lower_bound(live.begin(),live.end(),a,
            [](const LiveRegion& r,Address va){return r.range.end<=va;});
    };
    const auto free_span=[&](Range r) {
        if(intersects(r,ex.sys_heap)) return false;
        for(auto m:ex.system_modules) if(intersects(r,m)) return false;
        auto next=reservations.lower_bound(r.begin);
        if(next!=reservations.end() && next->first<r.end) return false;
        if(next!=reservations.begin() && std::prev(next)->second>r.begin) return false;
        auto cursor=r.begin;
        for(auto it=locate(cursor);it!=live.end() && cursor<r.end;++it) {
            if(it->range.begin>cursor || it->state!=State::Free) return false;
            cursor=it->range.end;
        }
        return cursor>=r.end;
    };
    static constexpr Page zeros{};
    for(const auto& s:saved) {
        if(s.data.size()>UINT64_MAX-s.address) throw std::invalid_argument("saved range overflow");
        const auto end=s.address+s.data.size();
        for(auto pos=s.address;pos<end;) {
            auto it=locate(pos);
            if(it==live.end() || it->range.begin>pos) {
                const auto next=it==live.end()?end:std::min(end,it->range.begin);
                skip({pos,next},Skip::Unqueried);
                pos=next;
                continue;
            }
            const auto& l=*it;
            auto stop=std::min(end,l.range.end);
            bool excluded=ex.os_alloc_bases.contains(s.allocation) || ex.os_alloc_bases.contains(l.allocation) ||
                (s.mapping==Mapping::Private && ex.live_sys_stacks.contains(l.allocation));
            const auto cut=[&](Range r) {
                if(r.begin<=pos && pos<r.end) { excluded=true; stop=std::min(stop,r.end); }
                else if(pos<r.begin) stop=std::min(stop,r.begin);
            };
            cut(ex.sys_heap);
            for(auto m:ex.system_modules) cut(m);
            if(excluded) { skip({pos,stop},Skip::Excluded); pos=stop; continue; }
            auto allocation=l.allocation;
            if(l.state==State::Free) {
                auto after=reservations.upper_bound(pos);
                if(after!=reservations.begin() && std::prev(after)->second>pos) {
                    const auto prev=std::prev(after);
                    allocation=prev->first;
                    stop=std::min(stop,prev->second);
                } else {
                    const auto mask=gran-1;
                    auto span=spans.find(s.allocation);
                    Range reserve{};
                    if(s.mapping==Mapping::Private && span!=spans.end() && !(s.allocation&mask) &&
                       span->second<=UINT64_MAX-s.allocation && s.allocation<=pos &&
                       pos<s.allocation+span->second && free_span({s.allocation,s.allocation+span->second}))
                        reserve={s.allocation,s.allocation+span->second};
                    else {
                        const auto start=pos&~mask;
                        const auto wanted=round_up(stop,mask);
                        auto free_end=l.range.end;
                        for(auto part=std::next(it);free_end<wanted && part!=live.end() &&
                            part->range.begin==free_end && part->state==State::Free;++part)
                            free_end=part->range.end;
                        auto limit=std::min(free_end,wanted);
                        if(after!=reservations.end()) limit=std::min(limit,after->first);
                        // Leave any excluded suffix untouched.
                        const auto trim=[&](Range r){if(r.begin>pos) limit=std::min(limit,r.begin);};
                        trim(ex.sys_heap);
                        for(auto m:ex.system_modules) trim(m);
                        if(free_span({start,limit})) reserve={start,limit};
                        else {
                            const auto next=std::min(stop,round_up(pos+1,mask));
                            skip({pos,next},Skip::OccupiedPrefix);
                            pos=next;
                            continue;
                        }
                    }
                    reservations.emplace(reserve.begin,reserve.end);
                    allocation=reserve.begin;
                    emit(Action::Reserve,reserve,allocation);
                    stop=std::min(stop,reserve.end);
                }
            }
            const Range range{pos,stop};
            const bool fresh=l.state!=State::Committed;
            auto protect=fresh?4U:l.protect;
            if(fresh) emit(Action::Commit,range,allocation,4);
            bool modified=false;
            for(auto page=pos;page<stop;) {
                const auto n=static_cast<std::size_t>(std::min<Address>(page_size-page%page_size,stop-page));
                const auto bytes=s.data.subspan(static_cast<std::size_t>(page-s.address),n);
                const bool same=fresh?!std::memcmp(zeros.data(),bytes.data(),n):(readable(protect) && equal(page,bytes));
                if(!same) {
                    ++plan.dirty_pages;
                    emit(Action::CoalescedWrite,{page,page+n},allocation);
                    modified=true;
                }
                page+=n;
            }
            for(auto u=unlinked.lower_bound(pos);u!=unlinked.end() && u->first<stop;++u) {
                if(stop-u->first<width) continue;
                Address value=0;
                for(unsigned i=0;i<width;++i)
                    value|=Address(s.data[static_cast<std::size_t>(u->first-s.address)+i])<<(8*i);
                if(value==u->second) {
                    emit(Action::ClearUnlinkedDebugPtr,{u->first,u->first+width},allocation);
                    modified=true;
                }
            }
            if(modified && !writable(protect)) { emit(Action::ProtectTempRW,range,allocation,4); protect=4; }
            if(protect!=s.protect) emit(Action::RestoreProtect,range,allocation,s.protect);
            if(modified && executable(s.protect)) emit(Action::FlushICache,range,allocation);
            pos=stop;
        }
    }
    plan.write_calls=phases[static_cast<unsigned>(Action::CoalescedWrite)].size();
    for(auto& ops:phases) plan.operations.insert(plan.operations.end(),ops.begin(),ops.end());
    return plan;
}
} // namespace timetransle::core
