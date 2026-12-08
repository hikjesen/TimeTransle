#pragma once

#include "timetransle/shared/ipc_protocol.hpp"

#include <array>
#include <memory>

namespace timetransle::controller {
class SnapshotEngine {
public:
    static constexpr std::size_t slot_count = 3;
    struct SlotInfo {
        std::size_t index{};
        bool occupied{};
        double size_mb{};
        double last_ms{};
        std::string saved_at;
    };
    struct OperationResult {
        bool ok{};
        ErrorCode error{ErrorCode::ok};
        std::int64_t saved_virtual_qpc{};
        double size_mb{};
        double duration_ms{};
        std::string saved_at;
    };

    SnapshotEngine();
    ~SnapshotEngine();
    bool attach_session(std::uint32_t pid);
    void clear();
    bool park_barrier(std::uint32_t timeout_ms = 3000);
    void release_barrier();
    OperationResult save(std::size_t slot, std::int64_t virtual_qpc, std::uint64_t cs_list_rva,
                         std::uint64_t cs_debug_slist_rva, std::uint64_t sys_heap_base, std::uint64_t sys_heap_size);
    OperationResult load(std::size_t slot);
    bool clear_slot(std::size_t slot);
    std::array<SlotInfo, slot_count> slot_info() const;

private:
    struct Session;
    std::unique_ptr<Session> session_;
};
} // namespace timetransle::controller
