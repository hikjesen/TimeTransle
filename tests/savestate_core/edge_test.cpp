#include "restore_planner.hpp"
#include "check.hpp"
#include <algorithm>
#include <iostream>
#include <random>
using namespace timetransle::core;
int main() {
    constexpr Address base=0x10000;
    Buffer data(16*page_size,0xab);
    // One free granule reported in multiple fragments and two separate saved ranges.
    std::array<LiveRegion,2> free{{
        {{base,base+3*page_size},0,State::Free,Mapping::Private,0},
        {{base+3*page_size,base+16*page_size},0,State::Free,Mapping::Private,0}}};
    std::array<SavedRegion,2> saved{{
        {base+page_size,base,Mapping::Private,2,Bytes(data).subspan(page_size,page_size)},
        {base+4*page_size,base,Mapping::Private,4,Bytes(data).subspan(4*page_size,12*page_size)}}};
    auto plan=plan_restore(free,saved,{}, {},65536,{});
    CHECK(plan.skipped.empty() && plan.dirty_pages==13 && plan.write_calls==2);
    CHECK(plan.operations.front().range.end==base+65536);
    CHECK(std::count_if(plan.operations.begin(),plan.operations.end(),[](auto op){return op.action==Action::Reserve;})==1);
    // Confirm the ring keeps cursor, contents and all former pins on an oversized replacement.
    SnapshotStore ring(3,8192);
    Address pin=base;
    RegionInput tiny{base,Bytes(data).first(page_size)};
    CHECK(ring.push({{&tiny,1},{&pin,1},{}}));
    CHECK(ring.push({{&tiny,1},{&pin,1},{}}) && ring.seek(0));
    auto before=ring.rewind_bytes();
    std::mt19937 rng(53);
    for(auto& b:data) b=static_cast<Byte>(rng());
    RegionInput huge{base,data};
    CHECK(!ring.push({{&huge,1},{},{}}));
    CHECK(ring.rewind_bytes()==before && ring.history_size()==2 && ring.pins().contains(pin) && ring.step(1));
    // Structurally malformed payloads: unknown kind, wrong fill size, invalid match, unordered pins.
    for(unsigned mutation=0;mutation<6;++mutation) {
        Buffer wire;
        auto num=[&](Address n,unsigned w){while(w--){wire.push_back(static_cast<Byte>(n));n>>=8;}};
        num(mutation==0?0:0x34535454,4);num(mutation==1?0:1,4);num(mutation==2?2:0,8);num(0,8);num(1,8);
        if(mutation==2){num(2,8);num(1,8);}
        num(base,8);num(1,8);num(mutation==3?6:(mutation==4?1:3),1);num(2,2);num(0,2);
        auto f=std::tmpfile();
        CHECK(f && std::fwrite(wire.data(),1,wire.size(),f)==wire.size());
        std::rewind(f);
        CHECK(!SpillStore::read(f));
        std::fclose(f);
    }
    std::cout<<"fragmented free granule, rejected branch and malformed spill cases passed\n";
}
