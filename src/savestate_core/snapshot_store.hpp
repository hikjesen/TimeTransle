#pragma once
#include "page_codec.hpp"
#include <array>
#include <cstdio>
#include <deque>
#include <memory>
#include <optional>
#include <set>

namespace timetransle::core {
using Address = std::uint64_t;
using Page = std::array<Byte,page_size>;
struct RegionInput { Address address; Bytes bytes; };
struct PageRange { Address address; std::size_t first, count; };
struct Capture {
    std::span<const RegionInput> regions; // sorted, disjoint, whole pages
    std::span<const Address> pins;
    Bytes metadata; // controller-defined thread/region/QPC state
};

class SpillStore;
class Frame {
public:
    using Ptr = std::shared_ptr<const Frame>;
    Frame(const Frame&) = delete;
    Frame& operator=(const Frame&) = delete;
    static Ptr capture(const Capture&, Ptr parent = {},
                       std::size_t byte_limit = static_cast<std::size_t>(-1));
    bool read(Address page, Page& output) const;
    const auto& ranges() const { return ranges_; }
    const auto& pins() const { return pins_; }
    Bytes metadata() const { return metadata_; }
    std::size_t own_bytes() const;
    unsigned depth() const { return depth_; }
    static constexpr unsigned max_depth = 7;
private:
    Frame() = default;
    friend class SpillStore;
    friend class SnapshotStore;
    struct Entry {
        const Buffer* arena;
        const Entry* baseline;
        std::size_t offset;
        std::uint16_t length;
        Kind kind;
        Bytes payload() const;
        void unpack(Page&) const;
    };
    struct SlotPage {
        Buffer bytes;
        Entry entry;
        std::shared_ptr<const SlotPage> parent;
        unsigned depth;
    };
    static Ptr build(const Capture&, Ptr, std::size_t limit, bool manual);
    std::optional<std::size_t> index_of(Address page) const;
    const Entry& entry_at(std::size_t i) const;
    void append(Block, const Entry*, std::shared_ptr<const SlotPage> parent = {});
    bool manual_{};
    std::vector<std::shared_ptr<const SlotPage>> slot_pages_;
    Ptr parent_;
    unsigned depth_{};
    std::vector<PageRange> ranges_;
    std::vector<Entry> pages_;
    Buffer arena_, metadata_;
    std::vector<Address> pins_;
};

class SpillStore {
public:
    // A self-contained single frame at the current FILE position.
    static bool write(std::FILE*, const Frame&);
    static Frame::Ptr read(std::FILE*, bool manual = false);
};

class PinnedVaPlanner {
public:
    static constexpr std::size_t capacity=16384;
    bool include(std::span<const Address> bases);
    const auto& bases() const { return bases_; }
private:
    std::set<Address> bases_;
};

class SnapshotStore {
public:
    SnapshotStore(std::size_t slots, std::size_t rewind_budget);
    bool save(std::size_t slot, const Capture&);
    bool clear(std::size_t slot);
    bool spill(std::size_t slot);
    const Frame* load(std::size_t slot);
    bool push(const Capture&);
    const Frame* seek(std::size_t index);
    const Frame* step(int direction);
    const Frame* history(std::size_t index) const;
    std::size_t history_size() const { return ring_.size(); }
    std::size_t rewind_bytes() const { return ring_bytes_; }
    const auto& pins() const { return pinned_.bases(); }
private:
    struct Close { void operator()(std::FILE* f) const { std::fclose(f); } };
    struct Slot {
        Frame::Ptr frame;
        std::unique_ptr<std::FILE,Close> file;
        std::vector<Address> cold_pins;
    };
    bool propose(PinnedVaPlanner&, std::size_t omit_slot, std::size_t first,
                 std::size_t end, std::span<const Address> addition) const;
    std::vector<Slot> slots_;
    std::deque<Frame::Ptr> ring_;
    std::size_t budget_, ring_bytes_{}, cursor_{};
    PinnedVaPlanner pinned_;
};
} // namespace timetransle::core
