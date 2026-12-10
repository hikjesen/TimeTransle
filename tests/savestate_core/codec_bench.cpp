#include "page_codec.hpp"
#include "check.hpp"
#include <chrono>
#include <iostream>
#include <random>
using namespace timetransle::core;
int main() {
    std::mt19937 rng(712);
    Buffer page(page_size),old(page_size),out(page_size);
    for(unsigned pattern=0;pattern<5;++pattern) {
        for(std::size_t i=0;i<page_size;++i) {
            switch(pattern) {
            case 0: page[i]=0;break;
            case 1: page[i]=static_cast<Byte>(i%32==0?i/32:0);break;
            case 2: page[i]=static_cast<Byte>(i%8<3?i>>(i%8):0);break;
            default: page[i]=static_cast<Byte>(rng());break;
            }
        }
        old=page;
        if(pattern==4) for(unsigned i=0;i<8;++i) page[176+i]^=19;
        auto start=std::chrono::steady_clock::now();
        Block block;
        for(unsigned i=0;i<8192;++i) block=pattern==4?encode_delta(page,old):encode(page);
        const auto enc=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
        start=std::chrono::steady_clock::now();
        for(unsigned i=0;i<8192;++i)
            CHECK(pattern==4?decode_delta(block.kind,block.payload,old,out):decode(block.kind,block.payload,out));
        const auto dec=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
        CHECK(out==page);
        std::cout<<pattern<<','<<block.payload.size()<<','<<32/enc<<','<<32/dec<<'\n';
    }
}
