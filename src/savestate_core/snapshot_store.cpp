#include "snapshot_store.hpp"
#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace timetransle::core {
namespace {
bool valid_range(Address addr, std::uint64_t count) {
    return addr%page_size==0 && count && count <= (UINT64_MAX-addr)/page_size;
}
bool put(std::FILE* file, std::uint64_t n, unsigned width) {
    std::array<Byte,8> bytes{};
    for (unsigned i=0;i<width;++i) bytes[i]=static_cast<Byte>(n>>(8*i));
    return std::fwrite(bytes.data(),1,width,file)==width;
}
bool get(std::FILE* file, std::uint64_t& n, unsigned width) {
    std::array<Byte,8> bytes{};
    if(std::fread(bytes.data(),1,width,file)!=width) return false;
    n=0;
    for(unsigned i=0;i<width;++i) n|=std::uint64_t(bytes[i])<<(8*i);
    return true;
}
bool write_bytes(std::FILE* f, Bytes b) {
    return b.empty() || std::fwrite(b.data(),1,b.size(),f)==b.size();
}
} // namespace

Bytes Frame::Entry::payload() const { return Bytes(owner->arena_).subspan(offset,length); }
void Frame::Entry::unpack(Page& out) const {
    if(!baseline) {
        (void)decode(kind,payload(),out);
        return;
    }
    baseline->unpack(out);
    Page diff;
    (void)decode(kind,payload(),diff);
    for(std::size_t i=0;i<page_size;++i) out[i]^=diff[i];
}
const Frame::Entry* Frame::find(Address page) const {
    if(page%page_size) return nullptr;
    auto it=std::upper_bound(ranges_.begin(),ranges_.end(),page,
        [](Address a,const PageRange& r){return a<r.address;});
    if(it==ranges_.begin()) return nullptr;
    --it;
    const auto index=(page-it->address)/page_size;
    return index<it->count ? &pages_[it->first+static_cast<std::size_t>(index)] : nullptr;
}
bool Frame::read(Address page,Page& out) const {
    auto e=find(page);
    if(!e) return false;
    e->unpack(out);
    return true;
}
void Frame::append(Block block,const Entry* baseline) {
    pages_.push_back({this,baseline,arena_.size(),static_cast<std::uint16_t>(block.payload.size()),block.kind});
    arena_.insert(arena_.end(),block.payload.begin(),block.payload.end());
}
Frame::Ptr Frame::capture(const Capture& input,Ptr parent,std::size_t byte_limit) {
    auto f=std::shared_ptr<Frame>(new Frame);
    if(parent && parent->depth()<max_depth) {
        f->parent_=std::move(parent);
        f->depth_=f->parent_->depth()+1;
    }
    f->pins_.assign(input.pins.begin(),input.pins.end());
    std::sort(f->pins_.begin(),f->pins_.end());
    f->pins_.erase(std::unique(f->pins_.begin(),f->pins_.end()),f->pins_.end());
    f->metadata_.assign(input.metadata.begin(),input.metadata.end());
    std::size_t total=0;
    Address end=0;
    for(auto r:input.regions) {
        const auto count=r.bytes.size()/page_size;
        if(r.address<end || r.bytes.size()%page_size || !valid_range(r.address,count) ||
           count>f->pages_.max_size()-total) throw std::invalid_argument("page layout");
        f->ranges_.push_back({r.address,total,count});
        total+=count;
        end=r.address+r.bytes.size();
    }
    f->pages_.reserve(total);
    Page scratch;
    static constexpr Page zeros{};
    for(auto r:input.regions) {
        for(std::size_t off=0;off<r.bytes.size();off+=page_size) {
            const auto data=r.bytes.subspan(off,page_size);
            auto old=f->parent_ ? f->parent_->find(r.address+off) : nullptr;
            if(old) {
                Bytes base;
                if(!old->baseline && old->kind==Kind::RawPage) base=old->payload();
                else if(!old->baseline && old->kind==Kind::ZeroPage) base=zeros;
                else { old->unpack(scratch); base=scratch; }
                if(!std::memcmp(data.data(),base.data(),page_size)) {
                    f->pages_.push_back(*old);
                    continue;
                }
                auto delta=encode_delta(data,base);
                if(delta.kind!=Kind::RawPage && base.data()!=zeros.data()) {
                    // Prefer a compact absolute fill when a textured page is cleared.
                    if(!std::memcmp(data.data(),data.data()+4,page_size-4)) f->append(encode(data),nullptr);
                    else f->append(std::move(delta),old);
                    continue;
                }
                if(base.data()==zeros.data()) {
                    f->append(std::move(delta),nullptr);
                    continue;
                }
            }
            f->append(encode(data),nullptr);
        }
    }
    if(f->own_bytes()>byte_limit) f->arena_.shrink_to_fit();
    return f;
}
std::size_t Frame::own_bytes() const {
    return sizeof(Frame)+arena_.capacity()+metadata_.capacity()+pages_.capacity()*sizeof(Entry)+
        ranges_.capacity()*sizeof(PageRange)+pins_.capacity()*sizeof(Address);
}

bool SpillStore::write(std::FILE* f,const Frame& frame) {
    if(!f || !put(f,0x34535454,4) || !put(f,1,4) || !put(f,frame.pins_.size(),8) ||
       !put(f,frame.metadata_.size(),8) || !put(f,frame.ranges_.size(),8)) return false;
    for(auto pin:frame.pins_) if(!put(f,pin,8)) return false;
    if(!write_bytes(f,frame.metadata_)) return false;
    Page scratch;
    for(auto r:frame.ranges_) {
        if(!put(f,r.address,8) || !put(f,r.count,8)) return false;
        for(std::size_t i=0;i<r.count;++i) {
            const auto& e=frame.pages_[r.first+i];
            auto kind=e.kind;
            Bytes payload=e.payload();
            Block full;
            if(e.baseline) {
                e.unpack(scratch);
                full=encode(scratch);
                kind=full.kind;
                payload=full.payload;
            }
            if(!put(f,static_cast<Byte>(kind),1) || !put(f,payload.size(),2) || !write_bytes(f,payload)) return false;
        }
    }
    return std::fflush(f)==0;
}
Frame::Ptr SpillStore::read(std::FILE* f) {
    std::uint64_t magic,version,pins,metadata,ranges;
    if(!f || !get(f,magic,4) || magic!=0x34535454 || !get(f,version,4) || version!=1 ||
       !get(f,pins,8) || pins>PinnedVaPlanner::capacity || !get(f,metadata,8) || !get(f,ranges,8)) return {};
    auto frame=std::shared_ptr<Frame>(new Frame);
    for(std::uint64_t i=0;i<pins;++i) {
        Address pin;
        if(!get(f,pin,8) || (i && pin<=frame->pins_.back())) return {};
        frame->pins_.push_back(pin);
    }
    Page scratch, decoded;
    while(metadata) {
        const auto n=static_cast<std::size_t>(std::min<std::uint64_t>(page_size,metadata));
        if(std::fread(scratch.data(),1,n,f)!=n) return {};
        frame->metadata_.insert(frame->metadata_.end(),scratch.begin(),scratch.begin()+n);
        metadata-=n;
    }
    Address end=0;
    for(std::uint64_t i=0;i<ranges;++i) {
        Address address,count;
        if(!get(f,address,8) || !get(f,count,8) || address<end || !valid_range(address,count) ||
           count>frame->pages_.max_size()-frame->pages_.size()) return {};
        end=address+count*page_size;
        frame->ranges_.push_back({address,frame->pages_.size(),static_cast<std::size_t>(count)});
        for(std::uint64_t p=0;p<count;++p) {
            std::uint64_t k,n;
            if(!get(f,k,1) || k>3 || !get(f,n,2) || n>page_size ||
               std::fread(scratch.data(),1,static_cast<std::size_t>(n),f)!=n) return {};
            auto payload=Bytes(scratch).first(static_cast<std::size_t>(n));
            auto kind=static_cast<Kind>(k);
            if(!decode(kind,payload,decoded)) return {};
            frame->append({kind,Buffer(payload.begin(),payload.end())},nullptr);
        }
    }
    return frame;
}

bool PinnedVaPlanner::include(std::span<const Address> bases) {
    std::vector<Address> inserted;
    for(auto b:bases) {
        if(bases_.insert(b).second) inserted.push_back(b);
        if(bases_.size()>capacity) {
            for(auto undo:inserted) bases_.erase(undo);
            return false;
        }
    }
    return true;
}
SnapshotStore::SnapshotStore(std::size_t slots,std::size_t budget):budget_(budget) {
    if(slots<3 || slots>16) throw std::invalid_argument("slot count");
    slots_.resize(slots);
}
bool SnapshotStore::propose(PinnedVaPlanner& proposed,std::size_t omit,std::size_t first,
                            std::size_t end,std::span<const Address> addition) const {
    if(!proposed.include(addition)) return false;
    for(std::size_t i=0;i<slots_.size();++i) {
        const auto& s=slots_[i];
        if(i!=omit && !proposed.include(s.frame?s.frame->pins():s.cold_pins)) return false;
    }
    for(auto i=first;i<end;++i) if(!proposed.include(ring_[i]->pins())) return false;
    return true;
}
bool SnapshotStore::save(std::size_t index,const Capture& input) {
    if(index>=slots_.size()) return false;
    PinnedVaPlanner next;
    if(!propose(next,index,0,ring_.size(),input.pins)) return false;
    auto parent=slots_[index].frame;
    if(!parent) for(const auto& s:slots_) if(s.frame) { parent=s.frame; break; }
    slots_[index]={Frame::capture(input,std::move(parent)),{},{}};
    pinned_=std::move(next);
    return true;
}
bool SnapshotStore::clear(std::size_t index) {
    if(index>=slots_.size()) return false;
    PinnedVaPlanner next;
    if(!propose(next,index,0,ring_.size(),{})) return false;
    slots_[index]={};
    pinned_=std::move(next);
    return true;
}
bool SnapshotStore::spill(std::size_t index) {
    if(index>=slots_.size()) return false;
    auto& s=slots_[index];
    if(!s.frame) return bool(s.file);
    std::unique_ptr<std::FILE,Close> file(std::tmpfile());
    if(!file || !SpillStore::write(file.get(),*s.frame)) return false;
    s.cold_pins=s.frame->pins();
    s.file=std::move(file);
    s.frame.reset();
    return true;
}
const Frame* SnapshotStore::load(std::size_t index) {
    if(index>=slots_.size()) return nullptr;
    auto& s=slots_[index];
    if(!s.frame && s.file) {
        if(std::fseek(s.file.get(),0,SEEK_SET)!=0) return nullptr;
        s.frame=SpillStore::read(s.file.get());
        if(s.frame) { s.file.reset(); s.cold_pins={}; }
    }
    return s.frame.get();
}
bool SnapshotStore::push(const Capture& input) {
    const auto keep=ring_.empty()?0:cursor_+1;
    auto f=Frame::capture(input,keep?ring_[keep-1]:nullptr,budget_);
    std::size_t used=ring_bytes_, first=0;
    for(auto i=keep;i<ring_.size();++i) used-=ring_[i]->own_bytes();
    while(f->own_bytes()>budget_ || used>budget_-f->own_bytes()) {
        if(first==keep) return false;
        auto end=first+1;
        while(end<keep && ring_[end]->depth()!=0) ++end;
        if(end==keep && f->depth()) f=Frame::capture(input,{},budget_);
        while(first<end) used-=ring_[first++]->own_bytes();
    }
    PinnedVaPlanner next;
    if(!propose(next,slots_.size(),first,keep,f->pins())) return false;
    // Allocate the new deque node before changing history or its cursor.
    ring_.push_back(f);
    ring_.erase(ring_.begin()+static_cast<std::ptrdiff_t>(keep),ring_.end()-1);
    while(first--) ring_.pop_front();
    cursor_=ring_.size()-1;
    ring_bytes_=used+f->own_bytes();
    pinned_=std::move(next);
    return true;
}
const Frame* SnapshotStore::history(std::size_t i) const { return i<ring_.size()?ring_[i].get():nullptr; }
const Frame* SnapshotStore::seek(std::size_t i) {
    if(i>=ring_.size()) return nullptr;
    cursor_=i;
    return history(i);
}
const Frame* SnapshotStore::step(int d) {
    if(d==-1 && cursor_>0) return seek(cursor_-1);
    if(d==1 && cursor_+1<ring_.size()) return seek(cursor_+1);
    return nullptr;
}
} // namespace timetransle::core
