#include "restore_planner.hpp"
#include "check.hpp"
#include <algorithm>
#include <iostream>
using namespace timetransle::core;
int main() {
    Buffer bytes(4*page_size,7);
    LiveRegion live{{65536,65536+bytes.size()},65536,State::Committed,Mapping::Private,2};
    SavedRegion saved{65536,65536,Mapping::Private,0x20,bytes};
    const Address owner=65536+page_size+16, debug=0x12345678;
    for(unsigned i=0;i<8;++i) bytes[page_size+16+i]=static_cast<Byte>(debug>>(8*i));
    Exclusions ex;
    ex.sys_heap={65536+3*page_size,65536+4*page_size};
    auto plan=plan_restore({&live,1},{&saved,1},{},ex,65536,
        [&](Address a,Bytes){return a==65536+2*page_size;},
        {{owner,debug},{owner+32,debug},{ex.sys_heap.begin,0x0707070707070707ULL}});
    CHECK(plan.dirty_pages==2 && plan.write_calls==1 && plan.skipped.size()==1);
    CHECK(plan.operations.size()==5 && plan.operations[0].action==Action::ProtectTempRW);
    CHECK(plan.operations[1].range.end==65536+2*page_size);
    CHECK(plan.operations[2].action==Action::ClearUnlinkedDebugPtr && plan.operations[2].range.begin==owner);
    CHECK(plan.operations[3].action==Action::RestoreProtect && plan.operations[4].action==Action::FlushICache);
    auto missing=plan_restore({},{&saved,1},{},{},65536,{}, {},4);
    CHECK(missing.skipped.front().reason==Skip::Unqueried);
    bool threw=false;
    try { (void)plan_restore({},{},{},{},9000,{}); } catch(const std::invalid_argument&) {threw=true;}
    CHECK(threw);
    std::cout<<"JIT permissions, pointer selection and write coalescing passed\n";
}
