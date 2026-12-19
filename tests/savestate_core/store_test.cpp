#include "snapshot_store.hpp"
#include "check.hpp"
#include <algorithm>
#include <iostream>
#include <numeric>
using namespace timetransle::core;
int main() {
    Buffer bytes(2*page_size);
    for(std::size_t i=0;i<bytes.size();++i) bytes[i]=static_cast<Byte>(i%239);
    RegionInput region{65536,bytes};
    std::vector<Address> pins{65536}, excessive(16385);
    std::iota(excessive.begin(),excessive.end(),Address(1));
    Capture cap{{&region,1},pins,{}};
    SnapshotStore store(3,48000);
    Page out;
    CHECK(store.save(0,cap));
    CHECK(store.spill(0) && store.spill(0));
    CHECK(store.load(0)->read(65536,out) && out[3]==3);
    CHECK(!store.load(0)->read(65537,out) && !store.load(0)->read(0,out));
    for(int i=0;i<45;++i) {
        bytes[3]=static_cast<Byte>(i);
        CHECK(store.push(cap) && store.rewind_bytes()<=48000);
        CHECK(store.save(1,cap));
        CHECK(store.load(1)->depth()<=Frame::max_depth);
        CHECK(store.load(1)->read(65536,out) && out[3]==i);
    }
    auto n=store.history_size();
    CHECK(n>1 && store.seek(n-2) && store.step(1) && !store.step(1) && store.step(-1));
    CHECK(store.push(cap) && store.history_size()<=n);
    CHECK(store.load(0)->read(65536,out) && out[3]==3);
    cap.pins=excessive;
    CHECK(!store.save(0,cap) && !store.push(cap));
    CHECK(store.load(0)->read(65536,out) && out[3]==3);
    CHECK(store.pins()==std::set<Address>{65536});
    PinnedVaPlanner planner;
    CHECK(planner.include(std::span(excessive).first(16384)));
    CHECK(!planner.include(excessive) && planner.bases().size()==16384);
    CHECK(store.clear(0) && !store.load(0) && !store.clear(9) && !store.spill(0));
    CHECK(!store.load(9) && !store.seek(n+10));
    SnapshotStore tiny(16,1);
    CHECK(!tiny.push(cap) && !tiny.history_size());
    bool threw=false;
    try { SnapshotStore invalid(2,0); } catch(const std::invalid_argument&) { threw=true; }
    CHECK(threw);
    threw=false;
    try { RegionInput bad{1,bytes}; (void)Frame::capture({{&bad,1},{},{}}); }
    catch(const std::invalid_argument&) { threw=true; }
    CHECK(threw);
    auto file=std::tmpfile();
    CHECK(file && !SpillStore::read(file));
    CHECK(SpillStore::write(file,*store.load(1)));
    const long length=std::ftell(file);
    CHECK(length>32);
    std::rewind(file);
    Buffer wire(static_cast<std::size_t>(length));
    CHECK(std::fread(wire.data(),1,wire.size(),file)==wire.size());
    std::fclose(file);
    for(std::size_t i=0;i<wire.size();++i) {
        file=std::tmpfile();
        CHECK(file && std::fwrite(wire.data(),1,i,file)==i);
        std::rewind(file);
        CHECK(!SpillStore::read(file));
        std::fclose(file);
    }
    std::cout<<"45 generations; "<<wire.size()<<" spill truncations\n";
}
