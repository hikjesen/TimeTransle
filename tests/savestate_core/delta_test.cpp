#include "page_codec.hpp"
#include "check.hpp"
#include <iostream>
using namespace timetransle::core;
int main() {
    Buffer baseline(4096,17),next=baseline;
    next[123]^=43;
    auto delta=encode_delta(next,baseline);
    CHECK(decode_delta(delta.kind,delta.payload,baseline,baseline) && baseline==next);
    CHECK(encode(Buffer{1,2,3,4,1}).kind==Kind::UniformPage);
    bool threw=false;
    try { (void)encode_delta(next,{}); } catch(const std::invalid_argument&) {threw=true;}
    CHECK(threw);
    // Raw block emitted by upstream liblz4 1.10, with an overlapping match and a length extension.
    const Buffer wire{31,90,1,0,255,25,80,49,50,51,52,53};
    Buffer decoded(305),expected(300,'Z');
    for(Byte c:Buffer{'1','2','3','4','5'}) expected.push_back(c);
    CHECK(decode(Kind::Lz4Block,wire,decoded) && decoded==expected);
    std::cout<<"aliased XOR decode and upstream raw-block fixture passed\n";
}
