#include "page_codec.hpp"
#include "check.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <random>
using namespace timetransle::core;
int main() {
    std::mt19937 rng(41093);
    Buffer original(4096), output(4096);
    for (int pattern=0;pattern<5;++pattern) {
        for (std::size_t i=0;i<original.size();++i) {
            switch(pattern) {
            case 0: original[i]=0; break;
            case 1: original[i]=static_cast<Byte>((i%16==0)?i/16:0); break;
            case 2: original[i]=static_cast<Byte>(i%8<3?i>>(i%8):0); break;
            case 3: original[i]=static_cast<Byte>(rng()); break;
            default: original[i]=static_cast<Byte>(i%4); break;
            }
        }
        const auto start=std::chrono::steady_clock::now();
        std::size_t size=0;
        for(int i=0;i<1024;++i) {
            auto b=encode(original);
            size=b.payload.size();
            CHECK(decode(b.kind,b.payload,output) && original==output);
        }
        const auto seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
        std::cout<<pattern<<" payload="<<size<<" encode+decode MiB/s="<<4/seconds<<'\n';
    }
    for(std::size_t n: {0U,1U,3U,4U,7U,12U,19U,255U,4096U,130001U}) {
        Buffer a(n), base(n), out(n);
        for(auto& x:a) x=static_cast<Byte>(rng());
        base=a;
        if(n) a[n/2]^=42;
        auto d=encode_delta(a,base);
        CHECK(decode_delta(d.kind,d.payload,base,out) && a==out);
        CHECK(n==0 || !decode_delta(d.kind,d.payload,{},out));
    }
    CHECK(encode(Buffer(64,7)).kind==Kind::UniformPage);
    CHECK(encode(Buffer(64)).payload.empty());
    Buffer out(32);
    for(const Buffer& bad:std::array<Buffer,6>{{{}, {0xf0}, {0x10,1,0,0}, {0,2,0}, {0x10}, {0xff,255}}})
        CHECK(!decode(Kind::Lz4Block,bad,out));
    CHECK(!decode(Kind::ZeroPage,{out},out));
    CHECK(!decode(Kind::UniformPage,{},out));
    CHECK(!decode(Kind::RawPage,{},out));
    for(int i=0;i<20000;++i) {
        Buffer input(rng()%96), dest(rng()%128);
        for(auto& v:input) v=static_cast<Byte>(rng());
        (void)decode(Kind::Lz4Block,input,dest);
    }
}
