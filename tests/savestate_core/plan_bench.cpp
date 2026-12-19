#include "restore_planner.hpp"
#include "check.hpp"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
using namespace timetransle::core;
int main(int argc,char** argv) {
    if(argc!=3) return 2;
    auto mib=std::stoul(argv[1]), pct=std::stoul(argv[2]);
    if(!mib || !pct || pct>100) return 2;
    Buffer target(mib*1024*1024,0xab), saved=target;
    const auto pages=target.size()/page_size, dirty=pages*pct/100;
    std::mt19937 rng(73);
    std::vector<std::size_t> runs(pages/8);
    std::iota(runs.begin(),runs.end(),0);
    std::shuffle(runs.begin(),runs.end(),rng);
    for(std::size_t i=0;i<dirty;++i) target[(runs[i/8]*8+i%8)*page_size+100]^=1;
    LiveRegion l{{65536,65536+saved.size()},65536,State::Committed,Mapping::Private,4};
    SavedRegion s{65536,65536,Mapping::Private,4,saved};
    auto start=std::chrono::steady_clock::now();
    auto plan=plan_restore({&l,1},{&s,1},{},{},65536,[&](Address a,Bytes b){
        return !std::memcmp(target.data()+(a-65536),b.data(),b.size());
    });
    double time=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
    CHECK(plan.dirty_pages==dirty);
    std::cout<<std::fixed<<std::setprecision(2)<<mib<<','<<pct<<','<<mib/time<<','<<dirty<<','<<plan.write_calls<<','
        <<100.0*(dirty-plan.write_calls)/dirty<<'\n';
}
