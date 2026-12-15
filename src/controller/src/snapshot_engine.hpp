#pragma once

#include "timetransle/shared/ipc_protocol.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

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
        std::string detail;
    };

    SnapshotEngine();
    ~SnapshotEngine();
    bool attach_session(std::uint32_t pid, std::uint32_t main_tid = 0);
    void clear();
    bool park_barrier(std::string& detail, std::uint32_t timeout_ms = 3000, HANDLE cancel = nullptr);
    void release_barrier();
    OperationResult save(std::size_t slot, std::int64_t virtual_qpc, std::int64_t audio_virtual_qpc,
                         std::uint64_t cs_list_rva, HANDLE cancel = nullptr);
    OperationResult load(std::size_t slot, HANDLE cancel = nullptr);
    bool clear_slot(std::size_t slot, HANDLE cancel = nullptr);
    std::array<SlotInfo, slot_count> slot_info() const;
    std::uint32_t health_flags() const;
    std::uint64_t sys_heap_peak_bytes() const;
    bool has_commit_failure() const;
    bool enter_commit_failure(std::string& detail);
    bool target_exited() const;
    bool terminate_target();

private:
    struct Session;
    std::unique_ptr<Session> session_;
};
} // namespace timetransle::controller
