#include "snapshot_store.hpp"
#include "check.hpp"
#include <cstdlib>
#include <iostream>
#include <new>

// All core containers use ordinary operator new. Check their outstanding allocation
// count after the store and its shared ancestors go out of scope.
namespace { std::size_t outstanding=0; }
void* operator new(std::size_t n) {
    if(auto p=std::malloc(n?n:1)) {++outstanding;return p;}
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept {if(p){--outstanding;std::free(p);}}
void operator delete(void* p,std::size_t) noexcept {::operator delete(p);}
void* operator new[](std::size_t n) {return ::operator new(n);}
void operator delete[](void* p) noexcept {::operator delete(p);}
void operator delete[](void* p,std::size_t) noexcept {::operator delete(p);}

int main() {
    using namespace timetransle::core;
    const auto baseline=outstanding;
    {
        SnapshotStore store(3,0);
        Buffer raw(128*page_size,42);
        RegionInput initial{65536,raw}, survivor{65536,Bytes(raw).first(page_size)};
        CHECK(store.save(0,{{&initial,1},{},{}}));
        CHECK(store.save(1,{{&survivor,1},{},{}}));
        const auto with_both=outstanding;
        CHECK(store.clear(0) && outstanding+127<=with_both);
        Page restored;
        CHECK(store.load(1)->read(65536,restored) && restored.front()==42);
    }
    {
        SnapshotStore store(16,128*1024);
        Buffer raw(12*page_size);
        RegionInput r{65536,raw};
        Address pin=65536;
        Capture input{{&r,1},{&pin,1},{}};
        for(unsigned i=0;i<320;++i) {
            raw[(i*133)%raw.size()]^=123;
            auto slot=i%16;
            CHECK(store.push(input) && store.save(slot,input) && store.spill(slot));
            if(i%4) CHECK(store.load(slot));
            if(i%5==0) CHECK(store.clear(slot));
        }
    }
    CHECK(outstanding==baseline);
    std::cout<<"320 cycles, net outstanding C++ allocations = 0\n";
}
