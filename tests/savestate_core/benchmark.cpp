#include "snapshot_store.hpp"
#include "check.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
using namespace timetransle::core;
using Clock=std::chrono::steady_clock;
double ms(Clock::time_point t) {return std::chrono::duration<double,std::milli>(Clock::now()-t).count();}

int main(int argc,char** argv) {
    if(argc!=3) return 2;
    auto mib=std::stoul(argv[1]), percent=std::stoul(argv[2]);
    if(!mib || !percent || percent>100) return 2;
    constexpr std::size_t MiB=1024*1024;
    Buffer game(mib*MiB);
    const auto pages=game.size()/page_size;
    std::mt19937 rng(73);
    for(std::size_t p=0;p<pages;++p) {
        auto page=std::span(game).subspan(p*page_size,page_size);
        switch(p%8) {
        case 0: for(auto& b:page) b=static_cast<Byte>(rng()); break;
        case 1: case 2:
            for(std::size_t j=0;j<page_size;j+=32) {
                auto field=static_cast<std::uint32_t>(p+j);
                for(unsigned k=0;k<4;++k) page[j+k]=static_cast<Byte>(field>>(8*k));
            }
            break;
        case 3: for(std::size_t j=0;j<page_size;j+=8) {
            page[j]=static_cast<Byte>(j);
            page[j+1]=static_cast<Byte>((j+p)>>8);
            page[j+3]=0x70;
        } break;
        case 4: for(std::size_t j=0;j<page_size;++j) page[j]=static_cast<Byte>(j%4); break;
        case 5: std::fill(page.begin(),page.end(),42); break;
        default: break;
        }
    }
    RegionInput region{65536,game};
    Address pin=65536;
    Capture cap{{&region,1},{&pin,1},{}};
    SnapshotStore store(3,512*MiB);
    auto start=Clock::now();
    CHECK(store.push(cap));
    auto key_ms=ms(start);
    const auto key=store.rewind_bytes();
    std::vector<std::size_t> runs(pages/8);
    std::iota(runs.begin(),runs.end(),0);
    double total=0,first_ms=0;
    std::vector<double> latencies;
    std::size_t delta=0,peak=key;
    for(int frame=1;frame<=60;++frame) {
        std::shuffle(runs.begin(),runs.end(),rng);
        for(std::size_t i=0;i<pages*percent/100;++i) {
            const auto p=runs[i/8]*8+i%8;
            const auto offset=p*page_size+(rng()%512)*8;
            for(unsigned k=0;k<8;++k) game[offset+k]^=static_cast<Byte>(1+rng()%255);
        }
        start=Clock::now();
        CHECK(store.push(cap));
        auto elapsed=ms(start);
        total+=elapsed;
        latencies.push_back(elapsed);
        if(frame==1) {delta=store.history(store.history_size()-1)->own_bytes(); first_ms=elapsed;}
        peak=std::max(peak,store.rewind_bytes());
    }
    auto last=store.history(store.history_size()-1);
    auto file=std::tmpfile();
    CHECK(file);
    start=Clock::now();
    CHECK(SpillStore::write(file,*last));
    double write_ms=ms(start);
    auto disk=std::ftell(file);
    std::rewind(file);
    start=Clock::now();
    auto cold=SpillStore::read(file);
    CHECK(cold);
    double read_ms=ms(start);
    std::fclose(file);
    Page sample;
    for(std::size_t p=0;p<pages;p+=113) {
        CHECK(cold->read(pin+p*page_size,sample));
        CHECK(std::equal(sample.begin(),sample.end(),game.begin()+p*page_size));
    }
    std::sort(latencies.begin(),latencies.end());
    std::cout<<std::fixed<<std::setprecision(2)<<mib<<','<<percent<<','<<key/double(MiB)<<','<<key_ms<<','
        <<delta/double(MiB)<<','<<first_ms<<','<<store.rewind_bytes()/double(MiB)<<','<<peak/double(MiB)<<','
        <<store.history_size()<<','<<total/60<<','<<latencies[56]<<','<<disk/double(MiB)<<','
        <<mib*1000/write_ms<<','<<mib*1000/read_ms<<std::endl;
}
