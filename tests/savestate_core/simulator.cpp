#include "nt_list_reconciler.hpp"
#include "check.hpp"
#include <algorithm>
#include <cstring>
#include <iostream>
#include <limits>
#include <random>

using namespace timetransle::core;
namespace {
constexpr Address fh=256,ch=512,heap=65536;
constexpr TebOffsets offsets{8,24,40,56};
constexpr Address teb(unsigned slot) { return 4096+128*slot; }
constexpr Address fls(unsigned slot) { return heap+64*slot; }
constexpr Address entry(unsigned slot) { return heap+1024+64*slot; }
constexpr Address owner(unsigned slot) { return slot%2?2048+32*slot:heap+2048+32*slot; }
constexpr Address allocation(unsigned slot) { return (2+slot)*65536; }
struct Thread { unsigned id; Address node; std::uint32_t regs; bool system; };
struct Reference {
    std::map<Address,Page> pages;
    std::map<unsigned,std::uint32_t> threads;
    Owners owners;
};
template<class W> void simulate() {
    constexpr unsigned allocs=6;
    Buffer mem(8*65536);
    std::array<bool,allocs> active{},reserved{};
    std::mt19937 rng(22041+sizeof(W));
    std::map<unsigned,Thread> threads;
    std::vector<Address> fr{fh}, cr{ch};
    Owners owners;
    SnapshotStore store(3,110000);
    std::map<unsigned,Reference> oracle;
    std::array<unsigned,3> slots{};
    unsigned serial=0,next_tid=1,loads=0;
    auto put=[&](Address a,Address n){for(unsigned i=0;i<sizeof(W);++i)mem[a+i]=static_cast<Byte>(n>>(8*i));};
    auto get=[&](Address a){Address n=0;for(unsigned i=0;i<sizeof(W);++i)n|=Address(mem[a+i])<<(8*i);return n;};
    auto relink=[&](const auto& ring){
        for(std::size_t i=0;i<ring.size();++i) {
            put(ring[i],ring[(i+1)%ring.size()]);
            put(ring[i]+sizeof(W),ring[(i+ring.size()-1)%ring.size()]);
        }
    };
    auto verify_ring=[&](const auto& nodes) {
        auto a=nodes.front();
        for(std::size_t i=0;i<nodes.size();++i) {
            CHECK(a==nodes[i]);
            auto next=get(a);
            CHECK(next<mem.size()-sizeof(W) && get(next+sizeof(W))==a);
            a=next;
        }
        CHECK(a==nodes.front());
    };
    MemoryView view{[&](Address a,std::span<Byte> b){
        if(a>=mem.size() || b.size()>mem.size()-a) return false;
        std::memcpy(b.data(),mem.data()+a,b.size());return true;
    },[](Address a){return a==fh || a==ch;},[](Address a){return a<4096;}};
    auto detach_unused=[&]{
        std::erase_if(fr,[&](Address n){return n!=fh && std::none_of(threads.begin(),threads.end(),
            [&](auto& pair){return pair.second.node==n;});});
        relink(fr);
    };
    auto spawn=[&](unsigned slot){
        if(threads.contains(slot)) return;
        auto n=fls(slot);
        threads.emplace(slot,Thread{next_tid++,n,static_cast<std::uint32_t>(rng()),slot==0});
        put(teb(slot)+offsets.fls,n);
        if(std::find(fr.begin(),fr.end(),n)==fr.end()) fr.push_back(n);
        relink(fr);
    };
    auto id_of=[](const Frame& f){
        auto b=f.metadata(); CHECK(b.size()>=12);
        return unsigned(b[0])|(unsigned(b[1])<<8)|(unsigned(b[2])<<16)|(unsigned(b[3])<<24);
    };
    auto restore=[&](const Frame& f){
        const auto& ref=oracle.at(id_of(f));
        // Decode controller-owned state from this frame, including after a cold load.
        auto data=f.metadata();
        std::size_t pos=4;
        auto word=[&] {
            CHECK(pos+4<=data.size());
            unsigned v=0;
            for(unsigned i=0;i<4;++i) v|=unsigned(data[pos++])<<(8*i);
            return v;
        };
        std::map<unsigned,std::uint32_t> saved_threads;
        Owners saved_owners;
        for(auto count=word();count>0;--count) {
            const auto tid=word();
            saved_threads[tid]=word();
        }
        for(auto count=word();count>0;--count) {
            const auto node=word();
            saved_owners[node]=word();
        }
        CHECK(pos==data.size() && saved_owners==ref.owners && saved_threads==ref.threads);
        auto before_threads=threads;
        std::vector<LiveThread> current;
        for(auto& [s,t]:threads) current.push_back({teb(s),saved_threads.contains(t.id)});
        auto fp=capture_fls<W>(view,current,offsets);
        auto cp=capture_cs_list<W>(view,ch,saved_owners);
        CHECK(fp && cp);
        std::vector<LiveRegion> layout;
        std::vector<SavedRegion> saved;
        std::map<Address,Page> decoded;
        for(auto range:f.ranges()) {
            auto a=range.address;
            CHECK(range.count==1 && f.read(a,decoded[a]));
            CHECK(decoded[a]==ref.pages.at(a));
            bool is_live=a==heap || active[static_cast<std::size_t>(a/65536-2)];
            layout.push_back({{a,a+page_size},a,is_live?State::Committed:State::Reserved,Mapping::Private,4});
            saved.push_back({a,a,Mapping::Private,4,decoded[a]});
        }
        CHECK(decoded.size()==ref.pages.size());
        auto plan=plan_restore(layout,saved,{}, {},65536,[&](Address a,Bytes b){
            return !std::memcmp(mem.data()+a,b.data(),b.size());
        },cp->unlinked_debug,sizeof(W));
        CHECK(plan.skipped.empty());
        for(auto op:plan.operations) {
            auto n=static_cast<std::size_t>(op.range.end-op.range.begin);
            if(op.action==Action::Commit) std::memset(mem.data()+op.range.begin,0,n);
            if(op.action==Action::CoalescedWrite)
                std::memcpy(mem.data()+op.range.begin,decoded.at(op.range.begin).data(),n);
            if(op.action==Action::ClearUnlinkedDebugPtr) std::memset(mem.data()+op.range.begin,255,n);
        }
        auto patches=[&](const Patches& list){
            for(const auto& p:list) std::memcpy(mem.data()+p.address,p.bytes.data(),p.bytes.size());
        };
        patches(*fp); patches(cp->patches);
        for(auto& [s,t]:threads) {
            const auto it=saved_threads.find(t.id);
            if(it==saved_threads.end()) { t.node=0; CHECK(get(teb(s)+offsets.fls)==0); }
            else if(!t.system) t.regs=it->second;
        }
        std::erase_if(fr,[&](Address a){return a!=fh && std::none_of(threads.begin(),threads.end(),
            [&](auto& kv){return kv.second.node==a;});});
        std::erase_if(cr,[&](Address a){return a!=ch && (!ref.owners.contains(a) || ref.owners.at(a)!=owners.at(a));});
        std::erase_if(owners,[&](const auto& kv){
            const bool removed=std::find(cr.begin(),cr.end(),kv.first)==cr.end();
            if(removed && kv.second<4096) CHECK(get(kv.second)==std::numeric_limits<W>::max());
            return removed;
        });
        // Independent expected heap image: derive field exceptions from logical ownership and order.
        auto expected=ref.pages.at(heap);
        auto expected_word=[&](Address a,Address v) {
            if(a>=heap && a<heap+page_size) for(unsigned i=0;i<sizeof(W);++i)
                expected[a-heap+i]=static_cast<Byte>(v>>(8*i));
        };
        for(const auto* ring:{&fr,&cr}) for(std::size_t i=0;i<ring->size();++i) {
            expected_word((*ring)[i],(*ring)[(i+1)%ring->size()]);
            expected_word((*ring)[i]+sizeof(W),(*ring)[(i+ring->size()-1)%ring->size()]);
        }
        for(auto [e,cs]:ref.owners) if(!owners.contains(e) && cs>=heap) expected_word(cs,std::numeric_limits<W>::max());
        CHECK(!std::memcmp(expected.data(),mem.data()+heap,page_size));
        for(unsigned i=0;i<allocs;++i) {
            auto a=allocation(i);
            active[i]=decoded.contains(a);
            CHECK(active[i]==ref.pages.contains(a));
            if(active[i]) CHECK(!std::memcmp(mem.data()+a,ref.pages.at(a).data(),page_size));
        }
        for(auto& [s,t]:threads) {
            const auto expected_reg=!t.system && ref.threads.contains(t.id)?ref.threads.at(t.id):before_threads.at(s).regs;
            CHECK(t.regs==expected_reg);
        }
        ++loads;
    };
    auto save=[&](bool rewind,unsigned slot) {
        Reference ref;
        std::vector<RegionInput> regions;
        std::vector<Address> pins;
        for(unsigned i=0;i<=allocs;++i) {
            auto a=i?allocation(i-1):heap;
            if(i && !active[i-1]) continue;
            regions.push_back({a,Bytes(mem).subspan(a,page_size)});
            pins.push_back(a);
            std::copy_n(mem.data()+a,page_size,ref.pages[a].begin());
        }
        for(auto& [s,t]:threads) ref.threads[t.id]=t.regs;
        ref.owners=owners;
        CHECK(capture_cs_owners<W>(view,ch)==std::optional<Owners>(owners));
        ++serial;
        Buffer meta;
        auto word=[&](Address v){for(unsigned i=0;i<4;++i) meta.push_back(static_cast<Byte>(v>>(8*i)));};
        word(serial);
        word(threads.size());
        for(const auto& [s,t]:threads) {word(t.id);word(t.regs);}
        word(owners.size());
        for(auto [node,cs]:owners) {word(node);word(cs);}
        Capture input{regions,pins,meta};
        CHECK(rewind?store.push(input):store.save(slot,input));
        if(!rewind) slots[slot]=serial;
        oracle.emplace(serial,std::move(ref));
    };
    relink(cr);spawn(0);spawn(1);save(false,0);
    for(unsigned step=0;step<2500;++step) {
        unsigned s=static_cast<unsigned>(rng()%8), slot=s%3, a=s%allocs;
        switch(rng()%13) {
        case 0: save(false,slot);break;
        case 1: if(slots[slot]) {const auto f=store.load(slot);CHECK(f && id_of(*f)==slots[slot]); restore(*f);}break;
        case 2: save(true,0);break;
        case 3: if(store.history_size()) restore(*store.seek(rng()%store.history_size()));break;
        case 4: CHECK(store.clear(slot));slots[slot]=0;break;
        case 5: spawn(s);break;
        case 6: if(s) {threads.erase(s);detach_unused();}break;
        case 7: if(!reserved[a] || active[a]) {
            active[a]=!active[a];reserved[a]=!active[a] && store.pins().contains(allocation(a));
            if(active[a]) std::fill_n(mem.begin()+allocation(a),page_size,Byte(0));
        }break;
        case 8:
            if(active[a]) mem[allocation(a)+rng()%page_size]^=static_cast<Byte>(1+rng()%255);
            if(threads.contains(s)) threads[s].regs=static_cast<std::uint32_t>(rng());
            break;
        case 9: {
            auto e=entry(s),cs=owner(s);
            if(owners.contains(e)) {owners.erase(e);std::erase(cr,e);put(cs,0);}
            else {owners[e]=cs;cr.push_back(e);put(e-sizeof(W),cs);put(cs,e-2*sizeof(W));}
            relink(cr);break;
        }
        case 10: if(threads.contains(s)) {
            auto n=rng()%3?fls(static_cast<unsigned>(rng()%8)):0;
            threads[s].node=n;put(teb(s)+offsets.fls,n);
            if(n && std::find(fr.begin(),fr.end(),n)==fr.end()) fr.push_back(n);
            detach_unused();
        }break;
        case 11: if(slots[slot]) CHECK(store.spill(slot));break;
        default: if(auto f=store.step(rng()%2?1:-1)) restore(*f);break;
        }
        verify_ring(fr);verify_ring(cr);
        for(auto& [sidx,t]:threads) {
            CHECK(get(teb(sidx)+offsets.fls)==t.node);
            CHECK(!t.node || std::find(fr.begin(),fr.end(),t.node)!=fr.end());
        }
        std::set<Address> union_pins;
        auto collect=[&](unsigned id){for(auto& [addr,p]:oracle.at(id).pages) union_pins.insert(addr);};
        for(auto id:slots) if(id) collect(id);
        for(std::size_t i=0;i<store.history_size();++i) collect(id_of(*store.history(i)));
        CHECK(union_pins==store.pins());
        for(unsigned i=0;i<allocs;++i) reserved[i]=!active[i] && store.pins().contains(allocation(i));
    }
    CHECK(loads>100);
    std::cout<<sizeof(W)*8<<"-bit steps=2500 restores="<<loads<<" captures="<<serial<<'\n';
}
} // namespace
int main(){simulate<std::uint32_t>();simulate<std::uint64_t>();}
