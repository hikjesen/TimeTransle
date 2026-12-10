#include "restore_planner.hpp"
#include "check.hpp"
#include <algorithm>
#include <cstring>
#include <iostream>
#include <random>

using namespace timetransle::core;
constexpr Address origin=0x10000;
constexpr std::size_t count=48;
struct Cell { State state; Protection protection; Address allocation; Mapping mapping; bool excluded; };

int main() {
    std::mt19937 rng(0x43a07);
    Buffer saved(count*page_size),memory(saved.size()),before(saved.size());
    std::size_t blocked=0,writes=0,skipped=0;
    for(unsigned trial=0;trial<10000;++trial) {
        std::array<Cell,count> cells;
        Exclusions ex;
        std::vector<LiveRegion> live;
        std::vector<SavedRegion> regions;
        std::map<Address,Address> spans;
        std::array<bool,count> eligible{};
        for(std::size_t g=0;g<3;++g) {
            const auto base=origin+g*65536;
            const auto live_base=(trial%5==1 && g==1)?base-65536:base;
            const bool image=rng()%6==0;
            const bool os=rng()%9==0,stack=rng()%6==0;
            const auto used=rng()%17;
            if(os) ex.os_alloc_bases.insert(live_base);
            if(stack) ex.live_sys_stacks.insert(live_base);
            if(!image) spans.emplace(base,65536);
            if(g==0 && trial%4==0) ex.sys_heap={base+2*page_size,base+6*page_size};
            if(g==2 && trial%3==0) ex.system_modules.push_back({base+8*page_size,base+12*page_size});
            for(std::size_t k=0;k<16;++k) {
                const auto i=g*16+k, addr=base+k*page_size;
                const auto state=k>=used?State::Free:(rng()%5==0?State::Reserved:State::Committed);
                const auto protect=std::array<Protection,5>{4,2,0x20,0x104,1}[rng()%5];
                cells[i]={state,protect,state==State::Free?0:live_base,image?Mapping::Image:Mapping::Private,false};
                if(!live.empty() && state==State::Free && live.back().state==state) live.back().range.end+=page_size;
                else live.push_back({{addr,addr+page_size},cells[i].allocation,state,cells[i].mapping,protect});
                const auto offset=i*page_size;
                auto data=std::span(saved).subspan(offset,page_size);
                // Vary every byte between pages; use a periodic pattern to keep generation cheap.
                for(std::size_t j=0;j<256;++j) data[j]=static_cast<Byte>(j*17+trial+i);
                for(std::size_t j=256;j<page_size;j*=2) std::memcpy(data.data()+j,data.data(),j);
                std::memcpy(memory.data()+offset,data.data(),page_size);
                if(state!=State::Committed || rng()%3) memory[offset+rng()%page_size]^=0x55;
                regions.push_back({addr,base,image?Mapping::Image:Mapping::Private,
                                   rng()%3?4U:0x20U,data});
            }
        }
        before=memory;
        // Independent per-page oracle, including occupancy of the aligned reservation prefix.
        for(std::size_t i=0;i<count;++i) {
            const auto addr=origin+i*page_size;
            auto& c=cells[i];
            const bool protected_va=(ex.sys_heap.begin<=addr && addr<ex.sys_heap.end) ||
                std::any_of(ex.system_modules.begin(),ex.system_modules.end(),[&](Range r){return r.begin<=addr && addr<r.end;});
            c.excluded=protected_va || ex.os_alloc_bases.contains(regions[i].allocation) ||
                ex.os_alloc_bases.contains(c.allocation) ||
                (c.mapping==Mapping::Private && ex.live_sys_stacks.contains(c.allocation));
            bool prefix=false;
            if(c.state==State::Free) {
                for(auto p=(i/16)*16;p<i;++p) {
                    const auto a=origin+p*page_size;
                    if(cells[p].state!=State::Free || (a>=ex.sys_heap.begin && a<ex.sys_heap.end) ||
                       std::any_of(ex.system_modules.begin(),ex.system_modules.end(),[&](Range r){return r.begin<=a && a<r.end;})) prefix=true;
                }
            }
            eligible[i]=!c.excluded && !prefix;
            blocked+=prefix && !c.excluded;
        }
        auto plan=plan_restore(live,regions,spans,ex,65536,[&](Address a,Bytes b){
            return !std::memcmp(memory.data()+(a-origin),b.data(),b.size());
        });
        for(auto op:plan.operations) {
            CHECK(op.range.begin>=origin && op.range.end<=origin+memory.size() && op.range.end>op.range.begin);
            for(auto a=op.range.begin;a<op.range.end;a+=page_size) {
                auto i=static_cast<std::size_t>((a-origin)/page_size);
                auto& c=cells[i];
                if(op.action!=Action::Reserve) CHECK(eligible[i]);
                switch(op.action) {
                case Action::Reserve:
                    CHECK(op.range.begin%65536==0 && c.state==State::Free);
                    CHECK(!(a>=ex.sys_heap.begin && a<ex.sys_heap.end));
                    for(auto m:ex.system_modules) CHECK(a<m.begin || a>=m.end);
                    c.state=State::Reserved; break;
                case Action::Commit:
                    CHECK(c.state==State::Reserved);
                    c.state=State::Committed; c.protection=4;
                    std::memset(memory.data()+(a-origin),0,page_size); break;
                case Action::ProtectTempRW: case Action::RestoreProtect:
                    CHECK(c.state==State::Committed); c.protection=op.protect; break;
                case Action::CoalescedWrite:
                    CHECK(c.state==State::Committed && c.protection==4);
                    std::memcpy(memory.data()+(a-origin),saved.data()+(a-origin),page_size); break;
                case Action::FlushICache: CHECK(c.protection==0x20); break;
                default: CHECK(false);
                }
            }
        }
        for(std::size_t i=0;i<count;++i) {
            const auto off=i*page_size;
            CHECK(!std::memcmp(memory.data()+off,(eligible[i]?saved:before).data()+off,page_size));
            if(eligible[i]) CHECK(cells[i].protection==regions[i].protect);
        }
        writes+=plan.write_calls;
        skipped+=plan.skipped.size();
    }
    std::cout<<"seed=0x43a07 layouts=10000 pages=480000 prefix_skips="<<blocked
             <<" write_calls="<<writes<<" skipped_ranges="<<skipped<<'\n';
}
