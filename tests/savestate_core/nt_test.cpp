#include "nt_list_reconciler.hpp"
#include "check.hpp"
#include <algorithm>
#include <iostream>
using namespace timetransle::core;

template<class W> void exercise() {
    Buffer mem(4096);
    MemoryView view{[&](Address a,std::span<Byte> b){
        if(a>=mem.size() || b.size()>mem.size()-a) return false;
        std::copy_n(mem.begin()+a,b.size(),b.begin()); return true;
    },[](Address a){return a==64;},[](Address a){return a<256;}};
    auto put=[&](Address a,W w){for(unsigned i=0;i<sizeof(W);++i) mem[a+i]=static_cast<Byte>(w>>(8*i));};
    auto links=[&](Address a,W n,W p){put(a,n);put(a+sizeof(W),p);};
    links(64,64,64);
    CHECK(capture_cs_owners<W>(view,64)->empty());
    CHECK(capture_cs_list<W>(view,64,{})->patches.empty());
    CHECK(!capture_cs_list<W>(view,0,{}));
    CHECK(capture_fls<W>(view,{},{0,8,16,24})->empty());
    links(64,512,512); links(512,64,64);
    put(512-sizeof(W),128);
    put(128,512-2*sizeof(W));
    auto owners=capture_cs_owners<W>(view,64);
    CHECK(owners && owners->at(512)==128 && !capture_cs_owners<W>(view,64,1));
    auto cs=capture_cs_list<W>(view,64,{});
    CHECK(cs && cs->patches.size()==2 && cs->patches[0].bytes==Buffer(sizeof(W),255));
    put(128,300);
    CHECK(capture_cs_list<W>(view,64,{})->patches.size()==1);
    put(512+sizeof(W),512);
    CHECK(!capture_cs_owners<W>(view,64) && !capture_cs_list<W>(view,64,*owners));
    links(512,64,64);
    put(1024,512);put(1100,512);
    std::array<LiveThread,2> threads{{{1024,true},{1100,false}}};
    auto f=capture_fls<W>(view,threads,{0,8,16,24});
    CHECK(f && f->size()==5 && f->front().address==1100 && f->front().bytes==Buffer(sizeof(W)));
    CHECK(!capture_fls<W>(view,threads,{0,8,16,24},1));
    put(1100,800);
    CHECK(!capture_fls<W>(view,threads,{0,8,16,24}));
    CHECK(!capture_fls<W>(view,threads,{4000,8,16,24}));
    CHECK(!clear_cs_debug_slist<W>(view,4095));
    constexpr Address high=0x712300000000ULL;
    MemoryView high_view{
        [&](Address a,std::span<Byte> b){return a>=high && view.read(a-high,b);},
        [](Address a){return a==high+64;},[](Address){return false;}};
    if constexpr(sizeof(W)==8) {
        links(64,W(high+512),W(high+512));
        links(512,W(high+64),W(high+64));
        put(512-sizeof(W),W(high+128));
        CHECK(capture_cs_owners<W>(high_view,high+64)->at(high+512)==high+128);
    } else CHECK(!capture_cs_owners<W>(high_view,high+64));
    std::fill_n(mem.begin()+300,2*sizeof(W),0xff);
    auto header=clear_cs_debug_slist<W>(view,300);
    CHECK(header && header->bytes[0]==0 && header->bytes[1]==0);
    if constexpr(sizeof(W)==4) CHECK(header->bytes==Buffer({0,0,0,0,0,0,255,255}));
    else CHECK(header->bytes==Buffer({0,0,1,0,0,0,0,0,15,0,0,0,0,0,0,0}));
}
int main(){exercise<std::uint32_t>();exercise<std::uint64_t>();std::cout<<"32/64-bit synthetic rings passed\n";}
