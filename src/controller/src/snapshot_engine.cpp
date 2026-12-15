#include "snapshot_engine.hpp"
#include "timetransle/shared/log.hpp"
#include "timetransle/shared/savestate_shared.hpp"
#include "timetransle/shared/win_handle.hpp"

#include <psapi.h>
#include <sddl.h>
#include <tlhelp32.h>
#include <winternl.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <format>
#include <iterator>
#include <map>
#include <set>
#include <vector>

namespace timetransle::controller {
namespace {
using NtQueryInformationThreadFn = NTSTATUS(NTAPI*)(
    HANDLE, ULONG, PVOID, ULONG, PULONG);
using NtQueryInformationProcessFn = NTSTATUS(NTAPI*)(
    HANDLE, PROCESSINFOCLASS, PVOID, ULONG, PULONG);
using NtQueryInformationFileFn = NTSTATUS(NTAPI*)(
    HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);

struct ThreadBasicInfo {
    NTSTATUS exit_status;
    PVOID teb_base_address;
    CLIENT_ID client_id;
    ULONG_PTR affinity_mask;
    LONG priority;
    LONG base_priority;
};

struct ModuleRange {
    std::uintptr_t base{};
    std::uintptr_t end{};
    std::wstring path;
    std::wstring filename;
    bool is_windows_sys{};
};

struct SavedRegion {
    std::uintptr_t base{};
    std::uintptr_t alloc_base{};
    std::size_t size{};
    DWORD protect{};
    DWORD type{};
    std::vector<std::uint8_t> data;
};

struct SavedThread {
    DWORD tid{};
    UniqueHandle handle;
    bool is_wow64{};
    WOW64_CONTEXT wow_ctx{};
    CONTEXT ctx64{};
    std::uintptr_t start_addr{};
    std::uint32_t exception_list{};
    std::uint32_t last_error{};
    std::uint32_t last_status{};
};

struct DibSnapshot {
    std::uint64_t hbitmap{};
    std::uint64_t bits{};
    std::uint64_t size{};
    std::uint32_t kind{};
    bool operator==(const DibSnapshot&) const = default;
};

struct Snapshot {
    struct SavedFilePos {
        HANDLE handle{};
        DWORD volume_serial{};
        DWORD file_index_high{};
        DWORD file_index_low{};
        LARGE_INTEGER pos{};
        UniqueHandle dup_handle;
        std::uint64_t generation{};
    };
    std::vector<SavedFilePos> file_positions;
    std::int64_t virtual_qpc{};
    std::int64_t audio_virtual_qpc{};
    std::uint64_t cs_list_rva{};
    std::size_t bytes{};
    SnapshotEngine::SlotInfo info;
    bool target_is_wow64{};
    std::map<std::uintptr_t, std::uintptr_t> cs_owner_at_save; // list entry -> critical section
    std::map<std::uintptr_t, std::size_t> priv_alloc_spans;
    std::vector<SavedRegion> regions;
    std::vector<SavedThread> threads;
    std::vector<DibSnapshot> dibs;
    std::vector<std::uintptr_t> private_heaps;

    bool pins_file(const FileLedgerEntry& entry) const {
        const auto handle = static_cast<std::uintptr_t>(entry.handle);
        return std::ranges::any_of(file_positions, [&](const SavedFilePos& file) {
            return file.generation == entry.generation && reinterpret_cast<std::uintptr_t>(file.handle) == handle;
        });
    }
};

bool starts_with_icase(const std::wstring& s, const std::wstring& prefix) {
    if (s.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (towlower(s[i]) != towlower(prefix[i])) return false;
    }
    return true;
}

std::wstring lower_str(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

bool is_kernel_shared_va(std::uintptr_t address) noexcept {
    return address >= 0x7ffe0000ULL && address < 0x7fff0000ULL;
}

bool is_writable_protect(DWORD p) {
    if (p & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    const DWORD base = p & 0xFF;
    return base == PAGE_READWRITE || base == PAGE_EXECUTE_READWRITE ||
           base == PAGE_WRITECOPY || base == PAGE_EXECUTE_WRITECOPY;
}

bool is_readable_private_protect(DWORD p) {
    if (p & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    const DWORD base = p & 0xFF;
    return base == PAGE_READONLY || base == PAGE_READWRITE || base == PAGE_WRITECOPY ||
           base == PAGE_EXECUTE_READ || base == PAGE_EXECUTE_READWRITE || base == PAGE_EXECUTE_WRITECOPY;
}

bool is_exec_protect(DWORD p) {
    const DWORD base = p & 0xFF;
    return base == PAGE_EXECUTE || base == PAGE_EXECUTE_READ ||
           base == PAGE_EXECUTE_READWRITE || base == PAGE_EXECUTE_WRITECOPY;
}

std::vector<ModuleRange> enum_modules(HANDLE proc) {
    std::vector<ModuleRange> result;
    HMODULE mods[1024];
    DWORD needed = 0;
    if (!EnumProcessModulesEx(proc, mods, sizeof(mods), &needed, LIST_MODULES_ALL)) return result;
    const auto count = std::min<std::size_t>(needed / sizeof(HMODULE), std::size(mods));
    wchar_t winDir[MAX_PATH]{};
    GetWindowsDirectoryW(winDir, MAX_PATH);
    std::wstring winPrefix(winDir);
    if (!winPrefix.empty() && winPrefix.back() != L'\\') winPrefix.push_back(L'\\');
    wchar_t program_data[MAX_PATH]{};
    const auto length = GetEnvironmentVariableW(L"ProgramData", program_data, MAX_PATH);
    std::wstring data_prefix = length && length < MAX_PATH ? program_data : L"";
    if (!data_prefix.empty() && data_prefix.back() != L'\\') data_prefix.push_back(L'\\');

    for (DWORD i = 0; i < count; ++i) {
        MODULEINFO mi{};
        wchar_t path[MAX_PATH]{};
        if (GetModuleInformation(proc, mods[i], &mi, sizeof(mi)) &&
            GetModuleFileNameExW(proc, mods[i], path, MAX_PATH)) {
            ModuleRange r;
            r.base = reinterpret_cast<std::uintptr_t>(mi.lpBaseOfDll);
            r.end = r.base + mi.SizeOfImage;
            r.path = path;
            auto slash = r.path.find_last_of(L"\\/");
            r.filename = lower_str(slash == std::wstring::npos ? r.path : r.path.substr(slash + 1));
            r.is_windows_sys = starts_with_icase(r.path, winPrefix) ||
                               (!data_prefix.empty() && starts_with_icase(r.path, data_prefix));
            result.push_back(std::move(r));
        }
    }
    return result;
}

const ModuleRange* find_module(const std::vector<ModuleRange>& mods, std::uintptr_t addr) {
    for (const auto& m : mods) {
        if (addr >= m.base && addr < m.end) return &m;
    }
    return nullptr;
}

bool is_hook_module(const ModuleRange* module) {
    return module && (module->filename == L"timetranslehook32.dll" ||
                      module->filename == L"timetranslehook64.dll");
}

ThreadDomain classify_thread(const SavestateSharedState* shared, DWORD tid, HANDLE thread_handle,
                             const std::vector<ModuleRange>& mods, NtQueryInformationThreadFn q_thr) {
    const auto recorded = thread_domain_get(shared, tid);
    if (recorded != ThreadDomain::unknown) return recorded;
    if (shared && tid == shared->main_tid) return ThreadDomain::rollback;
    std::uintptr_t start_addr{};
    if (thread_handle && q_thr && q_thr(thread_handle, 9, &start_addr, sizeof(start_addr), nullptr) == 0) {
        const auto* module = find_module(mods, start_addr);
        if (is_hook_module(module)) return ThreadDomain::tool;
        if (module && module->is_windows_sys) return ThreadDomain::system;
    }
    return ThreadDomain::rollback;
}

ThreadDomain classify_thread_id(const SavestateSharedState* shared, DWORD tid,
                                const std::map<DWORD, HANDLE>& handles,
                                const std::vector<ModuleRange>& mods, NtQueryInformationThreadFn q_thr) {
    const auto found = handles.find(tid);
    if (found != handles.end()) return classify_thread(shared, tid, found->second, mods, q_thr);
    const auto recorded = thread_domain_get(shared, tid);
    if (recorded != ThreadDomain::unknown) return recorded;
    if (shared && tid == shared->main_tid) return ThreadDomain::rollback;
    UniqueHandle thread(OpenThread(THREAD_QUERY_INFORMATION, FALSE, tid));
    return classify_thread(shared, tid, thread.get(), mods, q_thr);
}

template<class T>
bool read_remote(HANDLE proc, std::uintptr_t address, T& value) {
    SIZE_T read{};
    return ReadProcessMemory(proc, reinterpret_cast<const void*>(address), &value, sizeof(value), &read) &&
           read == sizeof(value);
}

std::vector<DibSnapshot> capture_dibs(const SavestateSharedState* shared, bool include_deferred = false) {
    std::vector<DibSnapshot> dibs;
    if (!shared) return dibs;
    for (const auto& entry : shared->dib_entries) {
        const auto hbitmap = static_cast<std::uint64_t>(
            _InterlockedCompareExchange64(const_cast<volatile LONG64*>(&entry.hbitmap), 0, 0));
        if (hbitmap <= 1) continue;
        const LONG del = InterlockedCompareExchange(const_cast<volatile LONG*>(&entry.delete_state), 0, 0);
        if (del == dib_delete_live || (include_deferred && del == dib_delete_deferred))
            dibs.push_back({hbitmap, entry.bits, entry.size, entry.kind});
    }
    std::sort(dibs.begin(), dibs.end(), [](const DibSnapshot& a, const DibSnapshot& b) {
        return a.hbitmap != b.hbitmap ? a.hbitmap < b.hbitmap : a.kind < b.kind;
    });
    return dibs;
}

bool all_saved_dibs_alive(const SavestateSharedState* shared, const std::vector<DibSnapshot>& saved) {
    const auto available = capture_dibs(shared, true);
    for (const auto& req : saved) {
        const bool found = std::any_of(available.begin(), available.end(), [&](const DibSnapshot& cur) {
            return cur == req;
        });
        if (!found) return false;
    }
    return true;
}

ErrorCode check_health_gate(const SavestateSharedState* shared) {
    const auto flags = shared_get_health_flags(shared);
    if (flags & health_dib_changed) return ErrorCode::savestate_dib_changed;
    if (flags & health_alloc_track_overflow) return ErrorCode::savestate_failed;
    if ((flags & health_foreign_audio_loaded) ||
        ((flags & health_audioses_loaded) && !shared->dsoal_active)) return ErrorCode::savestate_foreign_audio;
    if (flags & health_midi_active) return ErrorCode::savestate_midi_active;
    return ErrorCode::ok;
}

std::string health_detail(const SavestateSharedState* shared) {
    char module[512]{};
    WideCharToMultiByte(CP_UTF8, 0, shared->health_diag_module, -1, module, sizeof(module), nullptr, nullptr);
    return std::format("health_flags={:#x} dsoal_active={} health_diag flag={:#x} tid={} size={} module={}",
                       shared_get_health_flags(shared), static_cast<LONG>(shared->dsoal_active),
                       static_cast<LONG>(shared->health_diag_flag), static_cast<DWORD>(shared->health_diag_tid),
                       shared->health_diag_size, module);
}

std::vector<DWORD> enum_tids(DWORD pid) {
    std::vector<DWORD> tids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return tids;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID == pid) tids.push_back(te.th32ThreadID);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return tids;
}

struct LoadError {
    std::string* first{};

    template<class... Args>
    bool operator()(DWORD error, std::format_string<Args...> fmt, Args&&... args) const {
        if (first && first->empty())
            *first = std::format("{} err={}", std::format(fmt, std::forward<Args>(args)...), error);
        return false;
    }
};

struct MemoryOwnership {
    std::set<std::uintptr_t> os_bases; // Includes system and tool stacks.
    std::set<std::uintptr_t> rollback_stacks;
    std::set<std::uintptr_t> owned_private_bases;
    std::map<DWORD, std::uintptr_t> target_tebs;
    std::uintptr_t target_peb{};
};

struct SuspendedThreads {
    std::map<DWORD, HANDLE> handles;
    MemoryOwnership memory;

    SuspendedThreads() = default;
    SuspendedThreads(const SuspendedThreads&) = delete;
    SuspendedThreads& operator=(const SuspendedThreads&) = delete;

    bool suspend(DWORD pid, LoadError fail = {}) {
        for (;;) {
            auto tids = enum_tids(pid);
            if (tids.empty()) return fail(GetLastError(), "enum_tids pid={}", pid);
            bool added = false;
            for (DWORD tid : tids) {
                if (handles.count(tid)) continue;
                HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                       THREAD_SET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
                if (!th) {
                    const DWORD error = GetLastError();
                    if (error == ERROR_INVALID_PARAMETER) continue;
                    return fail(error, "OpenThread tid={}", tid);
                }
                if (GetProcessIdOfThread(th) != pid) { CloseHandle(th); continue; }
                UniqueHandle thread(th);
                auto handle = handles.emplace(tid, th).first;
                if (SuspendThread(th) == static_cast<DWORD>(-1)) {
                    const DWORD error = GetLastError();
                    handles.erase(handle);
                    DWORD exit_code{};
                    if (GetExitCodeThread(th, &exit_code) && exit_code != STILL_ACTIVE) continue;
                    return fail(error, "SuspendThread tid={}", tid);
                }
                static_cast<void>(thread.release());
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_CONTROL;
                if (!GetThreadContext(th, &ctx)) return fail(GetLastError(), "GetThreadContext tid={}", tid);
                added = true;
            }
            if (!added) break;
        }
        return !handles.empty() || fail(ERROR_NOT_FOUND, "suspend pid={}", pid);
    }

    void resume() {
        for (const auto& thread : handles) {
            ResumeThread(thread.second);
            CloseHandle(thread.second);
        }
        handles.clear();
    }

    void abandon() {
        for (const auto& thread : handles) CloseHandle(thread.second);
        handles.clear();
    }

    ~SuspendedThreads() { resume(); }
};

bool collect_os_memory(HANDLE proc, const SuspendedThreads& threads, bool wow, MemoryOwnership& memory, LoadError fail) {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    auto q_proc = std::bit_cast<NtQueryInformationProcessFn>(GetProcAddress(ntdll, "NtQueryInformationProcess"));
    auto q_thr = std::bit_cast<NtQueryInformationThreadFn>(GetProcAddress(ntdll, "NtQueryInformationThread"));
    const auto exclude = [&](std::uintptr_t address, LoadError on_error = {}) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQueryEx(proc, reinterpret_cast<void*>(address), &mbi, sizeof(mbi)))
            return on_error(GetLastError(), "VirtualQueryEx va={:#x}", address);
        if (!mbi.AllocationBase) return on_error(ERROR_INVALID_ADDRESS, "OS allocation va={:#x}", address);
        memory.os_bases.insert(reinterpret_cast<std::uintptr_t>(mbi.AllocationBase));
        return true;
    };

    PROCESS_BASIC_INFORMATION pbi{};
    auto status = q_proc(proc, ProcessBasicInformation, &pbi, sizeof(pbi), nullptr);
    if (status != 0) return fail(GetLastError(), "NtQueryInformationProcess(PEB) status={:#x}", static_cast<ULONG>(status));
    if (!exclude(reinterpret_cast<std::uintptr_t>(pbi.PebBaseAddress), fail)) return false;
    memory.target_peb = reinterpret_cast<std::uintptr_t>(pbi.PebBaseAddress);
    if (wow) {
        ULONG_PTR peb32 = 0;
        status = q_proc(proc, ProcessWow64Information, &peb32, sizeof(peb32), nullptr);
        if (status != 0) return fail(GetLastError(), "NtQueryInformationProcess(WOW64 PEB) status={:#x}", static_cast<ULONG>(status));
        if (!exclude(peb32, fail)) return false;
        memory.target_peb = static_cast<std::uintptr_t>(peb32);
    }
    for (const auto& [tid, th] : threads.handles) {
        ThreadBasicInfo tbi{};
        if (q_thr(th, 0, &tbi, sizeof(tbi), nullptr) != 0 || !tbi.teb_base_address)
            return fail(ERROR_NOT_FOUND, "native TEB unavailable tid={}", tid);
        auto teb = reinterpret_cast<std::uintptr_t>(tbi.teb_base_address);
        if (!exclude(teb, fail)) return false;
        if (wow) {
            // In compatibility mode CONTEXT.Rsp can point into the x86 business stack.
            // Read the native stack reservation from TEB64 (Windows build 26100).
            std::uintptr_t deallocation_stack{}, stack_base{};
            if (!read_remote(proc, teb + 0x1478, deallocation_stack) ||
                !read_remote(proc, teb + 0x08, stack_base))
                return fail(GetLastError(), "TEB64 native stack read tid={}", tid);
            if (!deallocation_stack && stack_base < 0x1000)
                return fail(ERROR_INVALID_ADDRESS, "TEB64 native stack missing tid={}", tid);
            if (!exclude(deallocation_stack ? deallocation_stack : stack_base - 0x1000, fail)) return false;
            std::int32_t offset{};
            teb += read_remote(proc, teb + 0x180C, offset) && offset > 0 && offset < 0x10000
                ? static_cast<std::uintptr_t>(offset) : 0x2000U;
            if (!exclude(teb)) continue;
        }
        memory.target_tebs.emplace(tid, teb);
    }
    return exclude(0x7ffe0000, fail);  // KUSER_SHARED_DATA
}

bool collect_thread_stack_bases(HANDLE proc, HANDLE thread, bool wow64, std::set<std::uintptr_t>& bases) {
    std::uintptr_t sp{};
    if (wow64) {
        WOW64_CONTEXT ctx{};
        ctx.ContextFlags = WOW64_CONTEXT_CONTROL;
        if (!Wow64GetThreadContext(thread, &ctx)) return false;
        sp = ctx.Esp;
    } else {
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (!GetThreadContext(thread, &ctx)) return false;
        sp = ctx.Rsp;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQueryEx(proc, reinterpret_cast<void*>(sp), &mbi, sizeof(mbi)) || !mbi.AllocationBase) return false;
    bases.insert(reinterpret_cast<std::uintptr_t>(mbi.AllocationBase));
    return true;
}

bool collect_ownership(HANDLE proc, SuspendedThreads& suspended, const SavestateSharedState* shared,
                       const std::vector<ModuleRange>& mods, NtQueryInformationThreadFn q_thr,
                       bool wow64, LoadError fail) {
    auto& memory = suspended.memory;
    memory = {};
    if (!collect_os_memory(proc, suspended, wow64, memory, fail)) return false;
    for (const auto& [tid, thread] : suspended.handles) {
        const bool rollback = classify_thread(shared, tid, thread, mods, q_thr) == ThreadDomain::rollback;
        auto& stacks = rollback ? memory.rollback_stacks : memory.os_bases;
        if (!collect_thread_stack_bases(proc, thread, wow64, stacks) && rollback)
            return fail(GetLastError(), "rollback stack missing tid={}", tid);
    }

    auto& owned = memory.owned_private_bases;
    for (const auto& entry : shared->alloc_entries) {
        const auto base = static_cast<std::uintptr_t>(entry.base);
        if (base > 2 && !(base & 1)) owned.insert(base);
    }
    // Parked reservations belong exclusively to other slots.
    for (LONG i = 0; i < shared->pin_count; ++i) {
        const auto& pin = shared->pin_entries[i];
        if (pin.state == pin_state_parked) owned.erase(pin.base);
    }
    owned.insert(memory.rollback_stacks.begin(), memory.rollback_stacks.end());
    for (auto base : memory.os_bases) owned.erase(base);
    return true;
}

bool is_rollback_image(const std::vector<ModuleRange>& mods, std::uintptr_t address) {
    const auto* module = find_module(mods, address);
    return module && !module->is_windows_sys && !is_hook_module(module);
}

bool is_wow64_target(HANDLE proc) {
    BOOL wow = FALSE;
    IsWow64Process(proc, &wow);
    return wow != FALSE;
}

std::uintptr_t target_ntdll_base(const std::vector<ModuleRange>& mods, bool wow64) {
    for (const auto& m : mods) {
        if (m.filename == L"ntdll.dll" && (m.base < 0x100000000ULL) == wow64) return m.base;
    }
    return 0;
}

bool read_target_pointer(HANDLE proc, std::uintptr_t address, bool wow64, std::uintptr_t& value) {
    if (wow64) {
        std::uint32_t pointer{};
        if (!read_remote(proc, address, pointer)) return false;
        value = pointer;
        return true;
    }
    std::uint64_t pointer{};
    if (!read_remote(proc, address, pointer)) return false;
    value = static_cast<std::uintptr_t>(pointer);
    return true;
}

bool check_cs_list_safepoint(HANDLE proc, const SavestateSharedState* shared,
                             const SuspendedThreads& suspended, const std::vector<ModuleRange>& mods,
                             NtQueryInformationThreadFn q_thr, bool wow64, std::uintptr_t head,
                             std::string& reason) {
    const auto check = [&]<class Word>() {
        Word address = static_cast<Word>(head);
        for (std::size_t count = 0; count < 65536; ++count) {
            Word links[2]{};
            if (!read_remote(proc, address, links)) {
                reason = std::format("RtlCriticalSectionList read failed at {:#x}", static_cast<std::uintptr_t>(address));
                return false;
            }
            if (address != static_cast<Word>(head)) {
                Word cs_word{};
                if (!read_remote(proc, static_cast<std::uintptr_t>(address) - sizeof(Word), cs_word)) {
                    reason = std::format("critical section pointer read failed at {:#x}",
                                         static_cast<std::uintptr_t>(address) - sizeof(Word));
                    return false;
                }
                const auto cs = static_cast<std::uintptr_t>(cs_word);
                if (cs) {
                    Word owner_word{};
                    const auto owner_offset = sizeof(Word) == 4 ? 0x0c : 0x10;
                    if (!read_remote(proc, cs + owner_offset, owner_word)) {
                        reason = std::format("critical section owner read failed at {:#x}", cs);
                        return false;
                    }
                    const auto owner = static_cast<DWORD>(owner_word);
                    if (owner) {
                        MEMORY_BASIC_INFORMATION mbi{};
                        if (!VirtualQueryEx(proc, reinterpret_cast<void*>(cs), &mbi, sizeof(mbi))) {
                            reason = std::format("critical section mapping unavailable at {:#x}", cs);
                            return false;
                        }
                        const auto base = reinterpret_cast<std::uintptr_t>(mbi.AllocationBase);
                        const bool rollback = (mbi.Type == MEM_PRIVATE && suspended.memory.owned_private_bases.contains(base)) ||
                                              (mbi.Type == MEM_IMAGE && is_rollback_image(mods, cs));
                        const auto owner_domain = classify_thread_id(shared, owner, suspended.handles, mods, q_thr);
                        if (rollback != (owner_domain == ThreadDomain::rollback)) {
                            reason = std::format("cross-domain critical section cs={:#x} owner_tid={} rollback={} owner_domain={}",
                                                 cs, owner, rollback, static_cast<std::uint32_t>(owner_domain));
                            return false;
                        }
                    }
                }
            }
            address = links[0];
            if (address == static_cast<Word>(head)) return true;
        }
        reason = std::format("RtlCriticalSectionList limit at {:#x}", head);
        return false;
    };
    return wow64 ? check.template operator()<std::uint32_t>()
                 : check.template operator()<std::uint64_t>();
}

bool check_safepoint(HANDLE proc, const SavestateSharedState* shared,
                     SuspendedThreads& suspended, const std::vector<ModuleRange>& mods,
                     NtQueryInformationThreadFn q_thr, bool wow64,
                     std::uint64_t cs_list_rva, std::string& reason) {
    for (const auto& [tid, thread] : suspended.handles) {
        if (classify_thread(shared, tid, thread, mods, q_thr) != ThreadDomain::rollback) continue;
        const bool parked = thread_domain_is_parked(shared, tid);
        CONTEXT native{};
        native.ContextFlags = CONTEXT_CONTROL;
        const bool got_native = GetThreadContext(thread, &native) != FALSE;
        WOW64_CONTEXT guest{};
        guest.ContextFlags = WOW64_CONTEXT_CONTROL;
        const bool got_guest = !wow64 || Wow64GetThreadContext(thread, &guest);
        const auto ip = static_cast<std::uintptr_t>(wow64 ? guest.Eip : native.Rip);
        const auto* module = find_module(mods, ip);
        if (!parked || !got_native || !got_guest || (wow64 && native.SegCs != 0x23) ||
            !module || module->filename != (wow64 ? L"timetranslehook32.dll" : L"timetranslehook64.dll")) {
            char name[512]{};
            if (module) WideCharToMultiByte(CP_UTF8, 0, module->filename.c_str(), -1, name, sizeof(name), nullptr, nullptr);
            reason = std::format("rollback unsafe tid={} parked={} cs={:#x} ip={:#x} module={}",
                                 tid, parked, native.SegCs, ip, *name ? name : "<unknown>");
            return false;
        }
    }
    if (!collect_ownership(proc, suspended, shared, mods, q_thr, wow64, {&reason})) return false;
    const auto peb = suspended.memory.target_peb;
    const std::uintptr_t process_heap_offset = wow64 ? 0x18 : 0x30;
    const std::uintptr_t fast_peb_lock_offset = wow64 ? 0x1c : 0x38;
    const std::uintptr_t loader_lock_offset = wow64 ? 0xa0 : 0x110;
    const std::uintptr_t heap_lock_variable_offset = wow64 ? 0xc8 : 0x160;
    const std::uintptr_t cs_owner_offset = wow64 ? 0x0c : 0x10;
    std::uintptr_t process_heap{}, fast_peb_lock{}, loader_lock{};
    if (!read_target_pointer(proc, peb + process_heap_offset, wow64, process_heap) ||
        !read_target_pointer(proc, peb + fast_peb_lock_offset, wow64, fast_peb_lock) ||
        !read_target_pointer(proc, peb + loader_lock_offset, wow64, loader_lock)) {
        reason = std::format("PEB lock pointer read failed at {:#x}", peb);
        return false;
    }
    const auto lock_owner = [&](std::uintptr_t lock, DWORD& owner) {
        std::uintptr_t owner_value{};
        if (!lock || !read_target_pointer(proc, lock + cs_owner_offset, wow64, owner_value)) return false;
        owner = static_cast<DWORD>(owner_value);
        return true;
    };
    DWORD owner{};
    if (fast_peb_lock && !lock_owner(fast_peb_lock, owner)) {
        reason = std::format("FastPebLock owner read failed at {:#x}", fast_peb_lock);
        return false;
    }
    if (owner && classify_thread_id(shared, owner, suspended.handles, mods, q_thr) == ThreadDomain::rollback) {
        reason = std::format("FastPebLock owned by rollback tid={}", owner);
        return false;
    }
    owner = 0;
    if (loader_lock && !lock_owner(loader_lock, owner)) {
        reason = std::format("LoaderLock owner read failed at {:#x}", loader_lock);
        return false;
    }
    if (owner && classify_thread_id(shared, owner, suspended.handles, mods, q_thr) == ThreadDomain::rollback) {
        reason = std::format("LoaderLock owned by rollback tid={}", owner);
        return false;
    }

    const auto check_heap_lock = [&](std::uintptr_t heap, bool rollback) {
        if (!heap) return true;
        std::uintptr_t lock{};
        if (!read_target_pointer(proc, heap + heap_lock_variable_offset, wow64, lock)) {
            reason = std::format("heap LockVariable read failed at {:#x}", heap);
            return false;
        }
        if (!lock) return true;
        DWORD lock_tid{};
        if (!lock_owner(lock, lock_tid)) {
            reason = std::format("heap lock owner read failed at {:#x}", lock);
            return false;
        }
        if (!lock_tid) return true;
        const auto domain = classify_thread_id(shared, lock_tid, suspended.handles, mods, q_thr);
        if (rollback != (domain == ThreadDomain::rollback)) {
            reason = std::format("{} lock owned across domain heap={:#x} lock={:#x} tid={} domain={}",
                                 rollback ? "rollback heap" : "ProcessHeap", heap, lock, lock_tid,
                                 static_cast<std::uint32_t>(domain));
            return false;
        }
        return true;
    };
    if (!check_heap_lock(process_heap, false) ||
        !check_heap_lock(shared->rollback_heap_handle, true)) return false;

    const auto ntdll_base = target_ntdll_base(mods, wow64);
    if (!ntdll_base) {
        reason = "target ntdll module is missing";
        return false;
    }
    if (!check_cs_list_safepoint(proc, shared, suspended, mods, q_thr, wow64,
            ntdll_base + static_cast<std::uintptr_t>(cs_list_rva), reason))
        return false;

    for (const auto& [tid, thread] : suspended.handles) {
        if (classify_thread(shared, tid, thread, mods, q_thr) != ThreadDomain::system) continue;
        std::uintptr_t ip{};
        if (wow64) {
            WOW64_CONTEXT context{};
            context.ContextFlags = WOW64_CONTEXT_CONTROL;
            if (!Wow64GetThreadContext(thread, &context)) {
                reason = std::format("system thread context failed tid={}", tid);
                return false;
            }
            ip = context.Eip;
        } else {
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL;
            if (!GetThreadContext(thread, &context)) {
                reason = std::format("system thread context failed tid={}", tid);
                return false;
            }
            ip = static_cast<std::uintptr_t>(context.Rip);
        }
        const auto* module = find_module(mods, ip);
        if (module && !module->is_windows_sys) {
            reason = std::format("system thread executing non-Windows code tid={} ip={:#x} module_base={:#x}",
                                 tid, ip, module->base);
            return false;
        }
    }
    return true;
}

bool cancelled(HANDLE cancel) {
    return cancel && WaitForSingleObject(cancel, 0) == WAIT_OBJECT_0;
}

bool suspend_at_safepoint(HANDLE proc, DWORD pid, const SavestateSharedState* shared,
                          std::uint64_t cs_list_rva, bool wow64, SuspendedThreads& suspended,
                          std::vector<ModuleRange>& mods, ErrorCode& error, std::string& detail, HANDLE cancel) {
    const auto start = GetTickCount64();
    const auto deadline = start + 450;
    const auto in_time = [&] { return GetTickCount64() < deadline && !cancelled(cancel); };
    detail.clear();
    error = ErrorCode::savestate_busy;
    if (cancelled(cancel)) {
        detail = "safepoint cancelled";
        return false;
    }
    mods = enum_modules(proc);
    if (mods.empty()) {
        error = ErrorCode::savestate_failed;
        detail = std::format("enum_modules pid={} err={}", pid, GetLastError());
        return false;
    }
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto q_thr = std::bit_cast<NtQueryInformationThreadFn>(GetProcAddress(ntdll, "NtQueryInformationThread"));
    // Only wait for rollback threads still present in the process.
    const auto tids = enum_tids(pid);
    while (GetTickCount64() < start + 250 && !cancelled(cancel) &&
           std::ranges::any_of(tids, [&](DWORD tid) {
               return thread_domain_get(shared, tid) == ThreadDomain::rollback &&
                      !thread_domain_is_parked(shared, tid);
           })) Sleep(2);
    for (unsigned attempt = 0; attempt < 8 && in_time(); ++attempt) {
        std::string suspend_error;
        if (!suspended.suspend(pid, {&suspend_error})) {
            error = ErrorCode::savestate_failed;
            detail = std::move(suspend_error);
            return false;
        }
        std::string reason;
        if (in_time() && check_safepoint(proc, shared, suspended, mods, q_thr, wow64, cs_list_rva, reason) &&
            in_time()) {
            error = ErrorCode::ok;
            detail.clear();
            return true;
        }
        detail = std::move(reason);
        suspended.resume();
        if (attempt + 1 < 8 && in_time()) Sleep(4);
    }
    if (cancelled(cancel)) detail = "safepoint cancelled";
    else if (detail.empty()) detail = "safepoint timeout";
    log_line("savestate", std::format("safepoint busy pid={} reason={}", pid, detail));
    return false;
}

template<class Word>
bool capture_cs_owners(HANDLE proc, std::uintptr_t head, std::map<std::uintptr_t, std::uintptr_t>& out,
                       LoadError fail);

UniqueHandle duplicate_disk_handle(HANDLE proc, HANDLE handle) {
    HANDLE raw{};
    if (!DuplicateHandle(proc, handle, GetCurrentProcess(), &raw, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return UniqueHandle{};
    UniqueHandle dup(raw);
    if (GetFileType(dup.get()) != FILE_TYPE_DISK) return UniqueHandle{};
    return dup;
}

bool capture_file_positions(HANDLE proc, HMODULE ntdll, SavestateSharedState* shared, Snapshot& snap,
                            LoadError fail) {
    struct Header {
        ULONG_PTR number_of_handles, reserved;
    };
    struct Entry {
        HANDLE handle_value;
        ULONG_PTR handle_count, pointer_count;
        ULONG granted_access, object_type_index, handle_attributes, reserved;
    };
    const auto query_process = std::bit_cast<NtQueryInformationProcessFn>(
        GetProcAddress(ntdll, "NtQueryInformationProcess"));
    const auto query_file = std::bit_cast<NtQueryInformationFileFn>(
        GetProcAddress(ntdll, "NtQueryInformationFile"));
    if (!query_process || !query_file) return fail(ERROR_PROC_NOT_FOUND, "file query APIs unavailable");
    std::vector<std::uint8_t> buffer(4096);
    for (int attempt = 0; attempt < 8; ++attempt) {
        ULONG needed{};
        const auto status = query_process(proc, static_cast<PROCESSINFOCLASS>(51), buffer.data(),
                                          static_cast<ULONG>(buffer.size()), &needed);
        if (status == static_cast<NTSTATUS>(0xc0000004U) || status == static_cast<NTSTATUS>(0xc0000023U)) {
            buffer.resize(needed > buffer.size() ? static_cast<std::size_t>(needed) + 4096 : buffer.size() * 2);
            continue;
        }
        if (status != 0) return fail(ERROR_INVALID_DATA, "NtQueryInformationProcess(51) status={:#x}",
                                     static_cast<ULONG>(status));
        const auto* header = reinterpret_cast<const Header*>(buffer.data());
        const auto* entries = reinterpret_cast<const Entry*>(header + 1);
        const auto max_entries = (buffer.size() - sizeof(Header)) / sizeof(Entry);
        if (header->number_of_handles > max_entries) return fail(ERROR_MORE_DATA, "truncated handle table");
        for (std::size_t i = 0; i < header->number_of_handles; ++i) {
            const auto& entry = entries[i];
            if (!(entry.granted_access & FILE_READ_DATA) ||
                (entry.granted_access & (FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE))) continue;
            auto* tracked = file_ledger_find(shared, reinterpret_cast<std::uintptr_t>(entry.handle_value));
            if (tracked && tracked->state != file_state_live) continue;
            auto dup = duplicate_disk_handle(proc, entry.handle_value);
            if (!dup.valid()) {
                if (tracked) return fail(GetLastError(), "tracked file unavailable handle={}", entry.handle_value);
                continue;
            }
            IO_STATUS_BLOCK iosb{};
            ULONG mode{};
            if (!tracked &&
                (query_file(dup.get(), &iosb, &mode, sizeof(mode), static_cast<FILE_INFORMATION_CLASS>(16)) != 0 ||
                 !(mode & (FILE_SYNCHRONOUS_IO_ALERT | FILE_SYNCHRONOUS_IO_NONALERT)))) continue;
            BY_HANDLE_FILE_INFORMATION info{};
            LARGE_INTEGER pos{};
            if (GetFileInformationByHandle(dup.get(), &info) && !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                SetFilePointerEx(dup.get(), LARGE_INTEGER{}, &pos, FILE_CURRENT)) {
                Snapshot::SavedFilePos saved{entry.handle_value, info.dwVolumeSerialNumber,
                                             info.nFileIndexHigh, info.nFileIndexLow, pos};
                if (tracked) {
                    saved.dup_handle = std::move(dup);
                    saved.generation = tracked->generation;
                }
                snap.file_positions.push_back(std::move(saved));
            } else if (tracked) {
                return fail(GetLastError(), "tracked file position unavailable handle={}", entry.handle_value);
            }
        }
        return true;
    }
    return fail(ERROR_MORE_DATA, "NtQueryInformationProcess(51) exceeded retries");
}

using CompareHandles = BOOL (WINAPI*)(HANDLE, HANDLE);
const auto compare_handles = std::bit_cast<CompareHandles>(
    GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "CompareObjectHandles"));

struct PreparedFile {
    UniqueHandle handle;
    LARGE_INTEGER pos;
};

bool prepare_files(HANDLE proc, const Snapshot& snap, std::vector<PreparedFile>& prepared, LoadError fail) {
    prepared.reserve(snap.file_positions.size());
    for (const auto& f : snap.file_positions) {
        auto live = duplicate_disk_handle(proc, f.handle);
        if (!live.valid()) return fail(GetLastError(), "file unavailable handle={}", f.handle);
        if (f.dup_handle.valid()) {
            if (!compare_handles || !compare_handles(f.dup_handle.get(), live.get()))
                return fail(ERROR_INVALID_HANDLE, "file object changed handle={}", f.handle);
        } else {
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(live.get(), &info) || info.dwVolumeSerialNumber != f.volume_serial ||
                info.nFileIndexHigh != f.file_index_high || info.nFileIndexLow != f.file_index_low)
                return fail(ERROR_INVALID_HANDLE, "file identity changed handle={}", f.handle);
        }
        LARGE_INTEGER cur{};
        if (!SetFilePointerEx(live.get(), LARGE_INTEGER{}, &cur, FILE_CURRENT))
            return fail(GetLastError(), "file position unavailable handle={}", f.handle);
        prepared.push_back({std::move(live), f.pos});
    }
    return true;
}

bool take_snapshot(HANDLE proc, SavestateSharedState* shared,
                   SuspendedThreads& suspended, const std::vector<ModuleRange>& mods,
                   Snapshot& snap, std::string& detail) {
    const LoadError fail{&detail};
    const auto& memory = suspended.memory;
    const auto& owned_private_bases = memory.owned_private_bases;
    snap.dibs = capture_dibs(shared);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!capture_file_positions(proc, ntdll, shared, snap, fail)) return false;
    for (auto& heap : shared->rb_private_heaps) {
        const auto handle = _InterlockedCompareExchange64(&heap, 0, 0);
        if (handle) snap.private_heaps.push_back(static_cast<std::uintptr_t>(handle));
    }
    auto q_thr = std::bit_cast<NtQueryInformationThreadFn>(GetProcAddress(ntdll, "NtQueryInformationThread"));

    for (const auto& [tid, th] : suspended.handles) {
        if (classify_thread(shared, tid, th, mods, q_thr) != ThreadDomain::rollback) continue;

        SavedThread st{};
        st.tid = tid;
        st.is_wow64 = snap.target_is_wow64;
        HANDLE duplicate{};
        if (!DuplicateHandle(GetCurrentProcess(), th, GetCurrentProcess(), &duplicate,
                             THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0))
            return fail(GetLastError(), "DuplicateHandle rollback tid={}", tid);
        st.handle.reset(duplicate);
        static_cast<void>(q_thr(th, 9, &st.start_addr, sizeof(st.start_addr), nullptr));
        const auto found = memory.target_tebs.find(tid);
        if (found == memory.target_tebs.end()) return fail(ERROR_NOT_FOUND, "rollback TEB missing tid={}", tid);
        const auto teb = found->second;
        if ((st.is_wow64 && !read_remote(proc, teb, st.exception_list)) ||
            !read_remote(proc, teb + (st.is_wow64 ? 0x034 : 0x068), st.last_error) ||
            !read_remote(proc, teb + (st.is_wow64 ? 0xbf4 : 0x1250), st.last_status))
            return fail(GetLastError(), "read rollback TEB tid={} va={:#x}", tid, teb);
        if (st.is_wow64) {
            st.wow_ctx.ContextFlags = WOW64_CONTEXT_FULL | WOW64_CONTEXT_FLOATING_POINT |
                                      WOW64_CONTEXT_EXTENDED_REGISTERS;
            if (!Wow64GetThreadContext(th, &st.wow_ctx))
                return fail(GetLastError(), "Wow64GetThreadContext rollback tid={}", tid);
        } else {
            st.ctx64.ContextFlags = CONTEXT_FULL;
            if (!GetThreadContext(th, &st.ctx64))
                return fail(GetLastError(), "GetThreadContext rollback tid={}", tid);
        }
        snap.threads.push_back(std::move(st));
    }

    // Pass 1 includes reserved-only parts of each owned allocation for pinning.
    std::uintptr_t addr = 0;
    MEMORY_BASIC_INFORMATION mbi{};
    while (VirtualQueryEx(proc, reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == sizeof(mbi)) {
        const auto base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        const auto ab = reinterpret_cast<std::uintptr_t>(mbi.AllocationBase);
        const auto next = base + mbi.RegionSize;
        if (mbi.Type == MEM_PRIVATE && owned_private_bases.contains(ab))
            snap.priv_alloc_spans[ab] = next - ab;
        if (next <= addr) break;
        addr = next;
    }

    // Pass 2 includes read-only and executable private pages (e.g. JIT code).
    addr = 0;
    while (VirtualQueryEx(proc, reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == sizeof(mbi)) {
        const auto base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        const auto alloc_base = reinterpret_cast<std::uintptr_t>(mbi.AllocationBase);
        const bool take = (mbi.Type == MEM_PRIVATE && owned_private_bases.contains(alloc_base) &&
                           is_readable_private_protect(mbi.Protect)) ||
                          (mbi.Type == MEM_IMAGE && is_writable_protect(mbi.Protect) && is_rollback_image(mods, base));
        if (mbi.State == MEM_COMMIT && take) {
            SavedRegion reg;
            reg.base = base;
            reg.alloc_base = alloc_base;
            reg.size = mbi.RegionSize;
            reg.protect = mbi.Protect;
            reg.type = mbi.Type;
            reg.data.resize(reg.size);
            SIZE_T read = 0;
            const BOOL ok = ReadProcessMemory(proc, mbi.BaseAddress, reg.data.data(), reg.size, &read);
            if (!ok || read != reg.size)
                return fail(ok ? ERROR_PARTIAL_COPY : GetLastError(),
                            "ReadProcessMemory snapshot va={:#x} bytes={} read={}", base, reg.size, read);
            snap.bytes += reg.size;
            snap.regions.push_back(std::move(reg));
        }
        const auto next = base + mbi.RegionSize;
        if (next <= addr) break;
        addr = next;
    }
    const auto base = target_ntdll_base(mods, snap.target_is_wow64);
    if (!base) return fail(ERROR_MOD_NOT_FOUND, "target ntdll missing during capture");
    const auto head = base + snap.cs_list_rva;
    return snap.target_is_wow64
        ? capture_cs_owners<std::uint32_t>(proc, head, snap.cs_owner_at_save, fail)
        : capture_cs_owners<std::uint64_t>(proc, head, snap.cs_owner_at_save, fail);
}

template<class Word>
bool capture_cs_owners(HANDLE proc, std::uintptr_t head, std::map<std::uintptr_t, std::uintptr_t>& out,
                       LoadError fail) {
    const Word start = static_cast<Word>(head);
    Word addr = start, previous = 0, tail = 0;
    for (unsigned count = 0; count < 65536; ++count) {
        const auto ptr = reinterpret_cast<void*>(static_cast<std::uintptr_t>(addr));
        Word links[2];
        if (!ReadProcessMemory(proc, ptr, links, sizeof(links), nullptr))
            return fail(GetLastError(), "ReadProcessMemory(CS links) va={:#x} previous={:#x}", addr, previous);
        if (count == 0) tail = links[1];
        else if (links[1] != previous)
            return fail(ERROR_INVALID_DATA, "CS va={:#x} previous={:#x} backlink={:#x}", addr, previous, links[1]);
        if (addr != start) {
            Word cs{};
            if (!ReadProcessMemory(proc, reinterpret_cast<void*>(addr - sizeof(Word)), &cs, sizeof(cs), nullptr))
                return fail(GetLastError(), "ReadProcessMemory(CS pointer) node={:#x} va={:#x}", addr, addr - sizeof(Word));
            out.emplace(addr, cs);
        }
        previous = addr;
        addr = links[0];
        if (addr == start)
            return previous == tail || fail(ERROR_INVALID_DATA, "CS head={:#x} previous={:#x} backlink={:#x}",
                                            start, previous, tail);
    }
    return fail(ERROR_INVALID_DATA, "CS list limit va={:#x} previous={:#x}", addr, previous);
}

struct CsPatch {
    std::uintptr_t address;
    std::vector<std::uint8_t> bytes;
};

template<class Word>
bool capture_cs_list(HANDLE proc, const Snapshot& snap, const std::vector<ModuleRange>& mods,
                     std::uintptr_t head, const auto& replaced, std::vector<CsPatch>& patches,
                     std::map<std::uintptr_t, std::uintptr_t>& unlinked_debug, LoadError fail) {
    struct RingEntry {
        Word addr;
        Word flink;
        Word blink;
    };
    std::vector<RingEntry> kept;
    const Word start = static_cast<Word>(head);
    Word addr = start, previous = 0, tail = 0;
    // DebugInfo begins two pointer widths before ProcessLocksList on both architectures.
    for (const auto& [entry, cs] : snap.cs_owner_at_save)
        if (cs) unlinked_debug.emplace(cs, entry - 2 * sizeof(Word));
    for (unsigned count = 0; count < 65536; ++count) {
        Word links[2];
        if (!read_remote(proc, addr, links))
            return fail(GetLastError(), "ReadProcessMemory(CS links) va={:#x} bytes={}", addr, sizeof(links));
        if (count == 0) tail = links[1];
        else if (links[1] != previous) return fail(ERROR_INVALID_DATA, "CS backlink va={:#x}", addr);

        bool detach = false;
        if (addr != start) {
            Word cs{};
            if (!read_remote(proc, addr - sizeof(Word), cs))
                return fail(GetLastError(), "ReadProcessMemory(CS owner) va={:#x}", addr - sizeof(Word));
            const auto saved = snap.cs_owner_at_save.find(addr);
            if (saved != snap.cs_owner_at_save.end() && saved->second == cs) {
                unlinked_debug.erase(cs);
            } else {
                // A new ProcessHeap CS survives the load, including its debug node.
                const auto* module = find_module(mods, addr);
                const bool in_ntdll = module && module->filename == L"ntdll.dll";
                detach = (!cs && !in_ntdll) || (cs && replaced(cs));
            }
        }
        if (!detach) kept.push_back({addr, links[0], links[1]});
        previous = addr;
        addr = links[0];
        if (addr != start) continue;
        if (previous != tail) return fail(ERROR_INVALID_DATA, "CS ring va={:#x}", head);
        for (std::size_t i = 0; i < kept.size(); ++i) {
            const auto& node = kept[i];
            const Word updated[]{kept[(i + 1) % kept.size()].addr, kept[(i + kept.size() - 1) % kept.size()].addr};
            if (node.flink == updated[0] && node.blink == updated[1] && !replaced(node.addr)) continue;
            CsPatch patch{node.addr, std::vector<std::uint8_t>(sizeof(updated))};
            std::memcpy(patch.bytes.data(), updated, sizeof(updated));
            patches.push_back(std::move(patch));
        }
        return true;
    }
    return fail(ERROR_INVALID_DATA, "CS ring limit va={:#x}", addr);
}

bool restore_cs_patch(HANDLE proc, const CsPatch& node, LoadError fail) {
    void* ptr = reinterpret_cast<void*>(node.address);
    const auto size = node.bytes.size();
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQueryEx(proc, ptr, &mbi, sizeof(mbi)))
        return fail(GetLastError(), "VirtualQueryEx(node) va={:#x} bytes={}", node.address, size);
    // Captured nodes were committed, and the restore loop never decommits pages.
    DWORD old = 0;
    if (!is_writable_protect(mbi.Protect) && !VirtualProtectEx(proc, ptr, size, PAGE_READWRITE, &old))
        return fail(GetLastError(), "VirtualProtectEx(node) va={:#x} bytes={} protect={:#x}", node.address, size, mbi.Protect);
    const BOOL wrote = WriteProcessMemory(proc, ptr, node.bytes.data(), size, nullptr);
    if (!wrote) fail(GetLastError(), "WriteProcessMemory(node) va={:#x} bytes={}", node.address, size);
    DWORD ignored;
    if (old && !VirtualProtectEx(proc, ptr, size, old, &ignored))
        return fail(GetLastError(), "VirtualProtectEx(node restore) va={:#x} bytes={} protect={:#x}", node.address, size, old);
    return wrote != FALSE;
}

std::vector<MEMORY_BASIC_INFORMATION> capture_memory_map(HANDLE proc) {
    std::vector<MEMORY_BASIC_INFORMATION> regions;
    std::uintptr_t address{};
    MEMORY_BASIC_INFORMATION mbi{};
    while (VirtualQueryEx(proc, reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == sizeof(mbi)) {
        regions.push_back(mbi);
        const auto next = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= address) break;
        address = next;
    }
    return regions;
}

const MEMORY_BASIC_INFORMATION* find_memory_region(
    const std::vector<MEMORY_BASIC_INFORMATION>& regions, std::uintptr_t address) {
    const auto it = std::upper_bound(regions.begin(), regions.end(), address,
        [](std::uintptr_t value, const MEMORY_BASIC_INFORMATION& mbi) {
            return value < reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        });
    if (it == regions.begin()) return nullptr;
    const auto& mbi = *std::prev(it);
    const auto base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
    return address < base + mbi.RegionSize ? &mbi : nullptr;
}

bool span_is_free(const std::vector<MEMORY_BASIC_INFORMATION>& regions,
                  std::uintptr_t base, std::size_t size) {
    const auto end = base + size;
    for (auto address = base; address < end;) {
        const auto* mbi = find_memory_region(regions, address);
        if (!mbi || mbi->State != MEM_FREE) return false;
        address = std::min(end, reinterpret_cast<std::uintptr_t>(mbi->BaseAddress) + mbi->RegionSize);
    }
    return true;
}

struct UndoEntry {
    enum class Kind { release, decommit, protect } kind{};
    std::uintptr_t base{};
    std::size_t size{};
    DWORD old_protect{};
};

bool undo_preflight(HANDLE proc, const std::vector<UndoEntry>& undo) {
    bool ok = true;
    for (auto it = undo.rbegin(); it != undo.rend(); ++it) {
        auto* address = reinterpret_cast<void*>(it->base);
        if (it->kind == UndoEntry::Kind::protect) {
            DWORD ignored{};
            if (!VirtualProtectEx(proc, address, it->size, it->old_protect, &ignored)) ok = false;
        } else if (it->kind == UndoEntry::Kind::decommit) {
            if (!VirtualFreeEx(proc, address, it->size, MEM_DECOMMIT)) ok = false;
        } else if (!VirtualFreeEx(proc, address, 0, MEM_RELEASE)) {
            ok = false;
        }
    }
    return ok;
}

void forget_released_allocation(SavestateSharedState* shared, std::uintptr_t base) {
    alloc_track_erase(shared, base);
    for (LONG i = 0; i < shared->rb_segment_count; ++i)
        _InterlockedCompareExchange64(&shared->rb_segments[i].base, 0, static_cast<LONG64>(base));
}

using AllocEntries = std::vector<std::pair<std::uint64_t, std::uint64_t>>;

void compact_alloc_entries(SavestateSharedState* shared, AllocEntries entries = {}) {
    for (const auto& entry : shared->alloc_entries) {
        const auto base = static_cast<std::uint64_t>(
            _InterlockedCompareExchange64(const_cast<volatile LONG64*>(&entry.base), 0, 0));
        if (base > 2 && !(base & 1)) entries.emplace_back(base, entry.size);
    }
    std::memset(shared->alloc_entries, 0, sizeof(shared->alloc_entries));
    InterlockedExchange(&shared->alloc_live_count, 0);
    for (const auto& [base, size] : entries) alloc_track_insert(shared, base, size);
}

struct DomainRecord {
    DWORD tid;
    ThreadDomain domain;
    LONG parked;
};

void compact_thread_domains(SavestateSharedState* shared, const SuspendedThreads& suspended,
                            std::vector<DomainRecord> entries = {}) {
    for (const auto& entry : shared->thread_domains) {
        const auto tid = static_cast<DWORD>(InterlockedCompareExchange(
            const_cast<volatile LONG*>(&entry.tid), 0, 0));
        if (!tid || tid == static_cast<DWORD>(thread_domain_tombstone) || !suspended.handles.contains(tid)) continue;
        const auto domain = static_cast<ThreadDomain>(InterlockedCompareExchange(
            const_cast<volatile LONG*>(&entry.domain), 0, 0));
        if (domain != ThreadDomain::unknown)
            entries.push_back({tid, domain, InterlockedCompareExchange(const_cast<volatile LONG*>(&entry.parked), 0, 0)});
    }
    std::memset(shared->thread_domains, 0, sizeof(shared->thread_domains));
    for (const auto& [tid, domain, parked] : entries) {
        thread_domain_set(shared, tid, domain);
        if (parked) thread_domain_set_parked(shared, tid, parked);
    }
}

bool same_thread(const SavedThread& saved, HANDLE live, NtQueryInformationThreadFn query) {
    if (compare_handles) return compare_handles(saved.handle.get(), live) != FALSE;
    FILETIME created{}, original{}, exited{}, kernel{}, user{};
    std::uintptr_t start{};
    return GetThreadTimes(saved.handle.get(), &original, &exited, &kernel, &user) &&
           GetThreadTimes(live, &created, &exited, &kernel, &user) &&
           CompareFileTime(&created, &original) == 0 &&
           query(live, 9, &start, sizeof(start), nullptr) == 0 && start == saved.start_addr;
}

bool load_snapshot(HANDLE proc, DWORD pid, std::size_t slot, const Snapshot& snap,
                   SavestateSharedState* shared, SuspendedThreads& suspended,
                   const std::vector<ModuleRange>& mods, std::string& first_error,
                   ErrorCode& error, bool& commit_started) {
    const LoadError fail{&first_error};
    error = ErrorCode::savestate_failed;
    const auto health_error = check_health_gate(shared);
    if (health_error != ErrorCode::ok) {
        error = health_error;
        first_error = health_detail(shared);
        return false;
    }
    if (!all_saved_dibs_alive(shared, snap.dibs)) {
        error = ErrorCode::savestate_dib_changed;
        first_error = "required GDI DIB/DC handle missing from live ledger";
        return false;
    }

    const auto& memory = suspended.memory;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto q_thr = std::bit_cast<NtQueryInformationThreadFn>(GetProcAddress(ntdll, "NtQueryInformationThread"));
    for (const auto& st : snap.threads) {
        const auto live = suspended.handles.find(st.tid);
        if (live == suspended.handles.end() || !same_thread(st, live->second, q_thr) ||
            classify_thread(shared, st.tid, live->second, mods, q_thr) != ThreadDomain::rollback)
            return fail(ERROR_NOT_FOUND, "rollback thread exited/changed tid={}", st.tid);
        if (!memory.target_tebs.contains(st.tid))
            return fail(ERROR_NOT_FOUND, "rollback TEB missing tid={}", st.tid);
    }
    for (const auto& [tid, thread] : suspended.handles) {
        if (classify_thread(shared, tid, thread, mods, q_thr) == ThreadDomain::rollback &&
            std::none_of(snap.threads.begin(), snap.threads.end(), [tid](const SavedThread& st) {
                return st.tid == tid;
            })) return fail(ERROR_INVALID_DATA, "new rollback thread tid={}", tid);
    }

    std::vector<PreparedFile> prepared_files;
    if (!prepare_files(proc, snap, prepared_files, fail)) return false;

    const auto memory_map = capture_memory_map(proc);
    if (memory_map.empty()) return fail(GetLastError(), "VirtualQueryEx memory map pid={}", pid);
    const auto skip_region = [&](const SavedRegion& reg) {
        if (reg.type == MEM_PRIVATE) return false;
        if (memory.os_bases.contains(reg.alloc_base) || is_kernel_shared_va(reg.base)) return true;
        if (reg.type == MEM_IMAGE) {
            const auto* module = find_module(mods, reg.base);
            return module && (module->is_windows_sys || is_hook_module(module));
        }
        return false;
    };

    std::size_t range_count{};
    for (const auto& reg : snap.regions) {
        if (skip_region(reg)) continue;
        const auto end = reg.base + reg.size;
        for (auto address = reg.base; address < end;) {
            const auto* mbi = find_memory_region(memory_map, address);
            if (!mbi) {
                error = ErrorCode::savestate_va_conflict;
                first_error = std::format("saved range has no live MBI va={:#x}", address);
                return false;
            }
            if (mbi->Protect & PAGE_GUARD) {
                error = ErrorCode::savestate_va_conflict;
                first_error = std::format("refusing to overwrite PAGE_GUARD va={:#x}", address);
                return false;
            }
            ++range_count;
            const auto live_end = reinterpret_cast<std::uintptr_t>(mbi->BaseAddress) + mbi->RegionSize;
            const auto next = std::min(end, live_end);
            const auto live_alloc_base = reinterpret_cast<std::uintptr_t>(mbi->AllocationBase);
            bool acceptable{};
            if (reg.type == MEM_PRIVATE) {
                acceptable = !memory.os_bases.contains(reg.alloc_base) &&
                    (mbi->State == MEM_FREE ||
                     (mbi->Type == MEM_PRIVATE && live_alloc_base == reg.alloc_base &&
                      (memory.owned_private_bases.contains(reg.alloc_base) || pin_table_find(shared, reg.alloc_base))));
            } else if (reg.type == MEM_IMAGE) {
                const auto* module = find_module(mods, address);
                acceptable = mbi->Type == MEM_IMAGE && live_alloc_base == reg.alloc_base &&
                    module && !module->is_windows_sys && module->base == reg.alloc_base;
            }
            if (!acceptable) {
                error = ErrorCode::savestate_va_conflict;
                first_error = std::format(
                    "saved VA conflict va={:#x} bytes={} state={:#x} type={:#x} allocation={:#x} saved_allocation={:#x}",
                    address, next - address, mbi->State, mbi->Type, live_alloc_base, reg.alloc_base);
                return false;
            }
            address = next;
        }
    }

    // Never release a heap still registered with the target's heap manager.
    const auto live_heap_count = std::clamp<LONG>(
        InterlockedCompareExchange(&shared->live_heap_count, 0, 0), 0,
        static_cast<LONG>(std::size(shared->live_heaps)));
    const std::set<std::uintptr_t> live_heaps(shared->live_heaps, shared->live_heaps + live_heap_count);
    for (const auto heap : snap.private_heaps) {
        if (!live_heaps.contains(heap)) return fail(ERROR_INVALID_HANDLE, "private heap destroyed heap={:#x}", heap);
    }
    std::map<std::uintptr_t, PinEntry*> reclamation;
    for (const auto base : memory.owned_private_bases) {
        if (snap.priv_alloc_spans.contains(base) || memory.rollback_stacks.contains(base) ||
            live_heaps.contains(base)) continue;
        const auto* mbi = find_memory_region(memory_map, base);
        if (!mbi || mbi->Type != MEM_PRIVATE || reinterpret_cast<std::uintptr_t>(mbi->AllocationBase) != base) continue;
        auto* pin = pin_table_find(shared, base);
        reclamation.emplace(base, pin && (pin->slot_mask & ~(1U << slot)) ? pin : nullptr);
    }

    // ProcessHeap, its FLS ring and ntdll's free debug nodes remain live.
    const auto replaced = [&](std::uintptr_t address) {
        const auto* mbi = find_memory_region(memory_map, address);
        if (!mbi) return false;
        if (mbi->Type == MEM_IMAGE) {
            return is_rollback_image(mods, address) && std::ranges::any_of(snap.regions, [&](const auto& region) {
                return region.type == MEM_IMAGE && address - region.base < region.size;
            });
        }
        const auto base = reinterpret_cast<std::uintptr_t>(mbi->AllocationBase);
        return mbi->Type == MEM_PRIVATE && !memory.os_bases.contains(base) &&
               (snap.priv_alloc_spans.contains(base) || reclamation.contains(base));
    };
    const auto ntdll_base = target_ntdll_base(mods, snap.target_is_wow64);
    if (!ntdll_base) return fail(ERROR_MOD_NOT_FOUND, "target_ntdll_base pid={}", pid);
    const auto cs_head = ntdll_base + snap.cs_list_rva;
    std::vector<CsPatch> cs_nodes;
    std::map<std::uintptr_t, std::uintptr_t> unlinked_debug;
    const bool captured_cs = snap.target_is_wow64
        ? capture_cs_list<std::uint32_t>(proc, snap, mods, cs_head, replaced, cs_nodes, unlinked_debug, fail)
        : capture_cs_list<std::uint64_t>(proc, snap, mods, cs_head, replaced, cs_nodes, unlinked_debug, fail);
    if (!captured_cs) return false;

    struct PreparedRange {
        std::uintptr_t base{};
        std::size_t size{};
        const SavedRegion* saved{};
        std::size_t saved_offset{};
    };
    std::vector<PreparedRange> prepared;
    std::vector<UndoEntry> undo;
    prepared.reserve(range_count);
    undo.reserve(range_count * 2);  // at most one reservation and one commit/protection change
    struct PreflightGuard {
        HANDLE process;
        const std::vector<UndoEntry>& changes;
        bool& committed;
        ErrorCode& error_code;
        ~PreflightGuard() {
            if (!committed && !undo_preflight(process, changes)) {
                committed = true;
                error_code = ErrorCode::savestate_commit_failed;
            }
        }
    } guard{proc, undo, commit_started, error};
    std::map<std::uintptr_t, std::size_t> reserved_allocations;
    const auto fail_preflight = [&](DWORD win_error, std::string message) {
        if (first_error.empty()) first_error = std::format("{} err={}", message, win_error);
        error = ErrorCode::savestate_va_conflict;
        return false;
    };

    std::vector<std::uint8_t> ro_check;
    for (const auto& reg : snap.regions) {
        if (skip_region(reg)) continue;
        const auto end = reg.base + reg.size;
        for (auto address = reg.base; address < end;) {
            const auto* mbi = find_memory_region(memory_map, address);
            const auto live_end = reinterpret_cast<std::uintptr_t>(mbi->BaseAddress) + mbi->RegionSize;
            const auto next = std::min(end, live_end);
            const auto size = next - address;
            if (mbi->State == MEM_FREE && !reserved_allocations.contains(reg.alloc_base)) {
                const auto span = snap.priv_alloc_spans.find(reg.alloc_base);
                if (span == snap.priv_alloc_spans.end() || !span_is_free(memory_map, reg.alloc_base, span->second))
                    return fail_preflight(ERROR_INVALID_ADDRESS, std::format(
                        "cannot reserve full allocation va={:#x}", reg.alloc_base));
                if (!VirtualAllocEx(proc, reinterpret_cast<void*>(reg.alloc_base), span->second,
                                    MEM_RESERVE, PAGE_NOACCESS))
                    return fail_preflight(GetLastError(), std::format(
                        "VirtualAllocEx reserve va={:#x} bytes={}", reg.alloc_base, span->second));
                undo.push_back({UndoEntry::Kind::release, reg.alloc_base, span->second, 0});
                reserved_allocations.emplace(reg.alloc_base, span->second);
            }
            if (mbi->State != MEM_COMMIT) {
                if (!VirtualAllocEx(proc, reinterpret_cast<void*>(address), size, MEM_COMMIT, PAGE_READWRITE))
                    return fail_preflight(GetLastError(), std::format(
                        "VirtualAllocEx commit va={:#x} bytes={}", address, size));
                undo.push_back({UndoEntry::Kind::decommit, address, size, 0});
            } else if (!is_writable_protect(mbi->Protect)) {
                // Skip VirtualProtectEx on unchanged read-only / executable pages (e.g. JIT code,
                // kernel-protected read-only mappings) to avoid unnecessary TLB shootdowns and errors.
                if (mbi->Protect == reg.protect) {
                    ro_check.resize(size);
                    SIZE_T read{};
                    const auto* saved_ptr = reg.data.data() + (address - reg.base);
                    if (ReadProcessMemory(proc, reinterpret_cast<void*>(address), ro_check.data(), size, &read) &&
                        read == size && std::memcmp(ro_check.data(), saved_ptr, size) == 0) {
                        address = next;
                        continue;
                    }
                }
                DWORD old_protect{};
                if (!VirtualProtectEx(proc, reinterpret_cast<void*>(address), size, PAGE_READWRITE, &old_protect))
                    return fail_preflight(GetLastError(), std::format(
                        "VirtualProtectEx preflight va={:#x} bytes={} protect={:#x}",
                        address, size, mbi->Protect));
                undo.push_back({UndoEntry::Kind::protect, address, size, old_protect});
            }
            prepared.push_back({address, size, &reg, address - reg.base});
            address = next;
        }
    }

    std::size_t max_range{};
    for (const auto& range : prepared) max_range = std::max(max_range, range.size);
    auto current = std::move(ro_check);
    current.resize(max_range);
    AllocEntries alloc_entries;
    alloc_entries.reserve(alloc_track_capacity + reserved_allocations.size());
    for (const auto& [base, span] : reserved_allocations) alloc_entries.emplace_back(base, span);
    std::vector<DomainRecord> domains;
    domains.reserve(suspended.handles.size());
    const auto width = snap.target_is_wow64 ? sizeof(std::uint32_t) : sizeof(std::uint64_t);
    CsPatch no_debug{0, std::vector<std::uint8_t>(width, 0xff)};

    commit_started = true;
    for (const auto& range : prepared) {
        SIZE_T read{};
        if (!ReadProcessMemory(proc, reinterpret_cast<void*>(range.base), current.data(), range.size, &read) ||
            read != range.size) {
            fail(GetLastError(), "ReadProcessMemory commit va={:#x} bytes={}", range.base, range.size);
            continue;
        }
        const auto* saved = range.saved->data.data() + range.saved_offset;
        bool wrote{};
        for (std::size_t offset = 0; offset < range.size; offset += 0x1000) {
            const auto chunk = std::min<std::size_t>(0x1000, range.size - offset);
            if (std::memcmp(current.data() + offset, saved + offset, chunk) == 0) continue;
            SIZE_T written{};
            const BOOL success = WriteProcessMemory(proc, reinterpret_cast<void*>(range.base + offset),
                                                     saved + offset, chunk, &written);
            if (!success || written != chunk)
                fail(success ? ERROR_PARTIAL_COPY : GetLastError(),
                     "WriteProcessMemory va={:#x} bytes={}", range.base + offset, chunk);
            wrote |= written != 0;
        }
        const auto range_end = range.base + range.size;
        for (auto it = unlinked_debug.lower_bound(range.base);
             it != unlinked_debug.end() && it->first < range_end; ++it) {
            const auto [cs, debug] = *it;
            if (range_end - cs >= width &&
                std::memcmp(saved + (cs - range.base), &debug, width) == 0) {
                no_debug.address = cs;
                restore_cs_patch(proc, no_debug, fail);
            }
        }
        DWORD ignored{};
        if (!VirtualProtectEx(proc, reinterpret_cast<void*>(range.base), range.size,
                              range.saved->protect, &ignored))
            fail(GetLastError(), "VirtualProtectEx restore va={:#x} bytes={} protect={:#x}",
                 range.base, range.size, range.saved->protect);
        if (wrote && is_exec_protect(range.saved->protect) &&
            !FlushInstructionCache(proc, reinterpret_cast<void*>(range.base), range.size))
            fail(GetLastError(), "FlushInstructionCache va={:#x} bytes={}", range.base, range.size);
    }
    for (const auto& node : cs_nodes) restore_cs_patch(proc, node, fail);

    for (const auto& st : snap.threads) {
        const auto teb = memory.target_tebs.at(st.tid);
        const auto write_field = [&](std::uintptr_t offset, std::uint32_t value) {
            if (!WriteProcessMemory(proc, reinterpret_cast<void*>(teb + offset), &value, sizeof(value), nullptr))
                fail(GetLastError(), "write rollback TEB tid={} va={:#x}", st.tid, teb + offset);
        };
        if (st.is_wow64) write_field(0, st.exception_list);
        write_field(st.is_wow64 ? 0x034 : 0x068, st.last_error);
        write_field(st.is_wow64 ? 0xbf4 : 0x1250, st.last_status);
        const HANDLE thread = suspended.handles.at(st.tid);
        if (!(st.is_wow64 ? Wow64SetThreadContext(thread, &st.wow_ctx)
                          : SetThreadContext(thread, &st.ctx64)))
            fail(GetLastError(), "{} tid={}", st.is_wow64 ? "Wow64SetThreadContext" : "SetThreadContext", st.tid);
    }
    for (const auto& file : prepared_files) {
        if (!SetFilePointerEx(file.handle.get(), file.pos, nullptr, FILE_BEGIN))
            fail(GetLastError(), "SetFilePointerEx handle={} pos={}", file.handle.get(), file.pos.QuadPart);
    }

    for (const auto& [base, pin] : reclamation) {
        if (pin) {
            if (!VirtualFreeEx(proc, reinterpret_cast<void*>(base), 0, MEM_DECOMMIT))
                fail(GetLastError(), "VirtualFreeEx decommit orphan va={:#x}", base);
            else InterlockedExchange(&pin->state, pin_state_parked);
        } else if (!VirtualFreeEx(proc, reinterpret_cast<void*>(base), 0, MEM_RELEASE)) {
            fail(GetLastError(), "VirtualFreeEx release orphan va={:#x}", base);
        } else {
            forget_released_allocation(shared, base);
        }
    }
    for (const auto& [base, _] : snap.priv_alloc_spans) {
        if (auto* pin = pin_table_find(shared, base)) InterlockedExchange(&pin->state, pin_state_live);
    }
    // Revive saved handles and keep post-save handles only while another slot needs them.
    const auto loaded_slot_bit = static_cast<LONG>(1U << slot);
    for (auto& entry : shared->file_entries) {
        if (entry.state < file_state_live) continue;
        const LONG other_pins = entry.slot_mask & ~loaded_slot_bit;
        InterlockedExchange(&entry.state, snap.pins_file(entry) ? file_state_live :
                            (other_pins ? file_state_deferred : file_state_reclaim));
    }
    for (auto& entry : shared->dib_entries) {
        const auto hbitmap = static_cast<std::uint64_t>(
            _InterlockedCompareExchange64(&entry.hbitmap, 0, 0));
        if (hbitmap <= 1) continue;
        const bool in_loaded = std::any_of(snap.dibs.begin(), snap.dibs.end(), [&](const DibSnapshot& d) {
            return d.hbitmap == hbitmap && d.kind == entry.kind;
        });
        if (in_loaded) {
            InterlockedExchange(&entry.delete_state, dib_delete_live);
        } else {
            const LONG other_pins = InterlockedCompareExchange(&entry.slot_mask, 0, 0) & ~loaded_slot_bit;
            InterlockedExchange(&entry.delete_state, other_pins ? dib_delete_deferred : dib_delete_reclaim);
        }
    }
    compact_alloc_entries(shared, std::move(alloc_entries));
    compact_thread_domains(shared, suspended, std::move(domains));

    const DWORD wait = WaitForSingleObject(proc, 0);
    if (wait == WAIT_FAILED) fail(GetLastError(), "WaitForSingleObject pid={}", pid);
    else if (wait != WAIT_TIMEOUT) fail(ERROR_PROCESS_ABORTED, "process exited pid={}", pid);
    if (!first_error.empty()) {
        error = ErrorCode::savestate_commit_failed;
        return false;
    }
    error = ErrorCode::ok;
    return true;
}
} // namespace

struct SnapshotEngine::Session {
    DWORD pid{};
    UniqueHandle process, request, parked, ev_park_wake, present_gate_go, mapping;
    SavestateSharedState* shared{};
    std::array<std::unique_ptr<Snapshot>, slot_count> slots{};
    std::unique_ptr<SuspendedThreads> held_suspended;
    bool commit_failed{};
    LONG last_barrier_gen_{};

    ~Session() {
        if (commit_failed && held_suspended) held_suspended->abandon();
        if (shared) {
            UnmapViewOfFile(shared);
        }
    }

    bool publish_pin_entries(std::size_t index, const Snapshot* replacement, std::string& detail) {
        struct PlannedPin {
            std::uint64_t size{};
            std::uint32_t slot_mask{};
            std::uint32_t state{pin_state_live};
        };
        std::map<std::uintptr_t, PlannedPin> pins;
        std::set<std::uintptr_t> newly_live;
        for (std::size_t i = 0; i < slots.size(); ++i) {
            const auto* snapshot = i == index ? replacement : slots[i].get();
            if (!snapshot) continue;
            const auto slot_bit = 1U << i;
            for (const auto& [base, size] : snapshot->priv_alloc_spans) {
                auto& pin = pins[base];
                pin.size = size;
                pin.slot_mask |= slot_bit;
                if (i == index && replacement) newly_live.insert(base);
            }
        }
        if (pins.size() > pin_table_capacity) {
            shared_set_health_flag(shared, health_pin_table_full);
            detail = "shared pin table capacity exceeded";
            return false;
        }

        const LONG old_count = InterlockedCompareExchange(&shared->pin_count, 0, 0);
        for (LONG i = 0; i < old_count; ++i) {
            const auto base = static_cast<std::uintptr_t>(shared->pin_entries[i].base);
            const auto found = pins.find(base);
            if (found == pins.end()) {
                if (InterlockedCompareExchange(&shared->pin_entries[i].state, 0, 0) == pin_state_parked) {
                    if (VirtualFreeEx(process.get(), reinterpret_cast<void*>(base), 0, MEM_RELEASE)) {
                        forget_released_allocation(shared, base);
                    } else {
                        log_line("savestate", std::format("parked pin release failed va={:#x} err={}",
                                                           base, GetLastError()));
                    }
                }
                continue;
            }
            if (newly_live.contains(base)) found->second.state = pin_state_live;
            else if (InterlockedCompareExchange(&shared->pin_entries[i].state, 0, 0) == pin_state_parked)
                found->second.state = pin_state_parked;
        }

        InterlockedExchange(&shared->pin_count, 0);
        std::memset(shared->pin_entries, 0, sizeof(shared->pin_entries));
        LONG output = 0;
        for (const auto& [base, pin] : pins) {
            auto& entry = shared->pin_entries[output++];
            entry.base = base;
            entry.size = pin.size;
            entry.slot_mask = pin.slot_mask;
            InterlockedExchange(&entry.state, static_cast<LONG>(pin.state));
        }
        InterlockedExchange(&shared->pin_count, output);

        for (auto& entry : shared->file_entries) {
            if (entry.state < file_state_live) continue;
            LONG mask = 0;
            for (std::size_t i = 0; i < slots.size(); ++i) {
                const auto* snapshot = i == index ? replacement : slots[i].get();
                if (snapshot && snapshot->pins_file(entry)) mask |= static_cast<LONG>(1U << i);
            }
            InterlockedExchange(&entry.slot_mask, mask);
            if (!mask) InterlockedCompareExchange(&entry.state, file_state_reclaim, file_state_deferred);
        }

        // Publish GDI DIB/DC pin masks across all occupied slots.
        for (auto& entry : shared->dib_entries) {
            const auto hbitmap = static_cast<std::uint64_t>(_InterlockedCompareExchange64(&entry.hbitmap, 0, 0));
            if (hbitmap <= 1) continue;
            LONG mask = 0;
            for (std::size_t i = 0; i < slots.size(); ++i) {
                const auto* snapshot = i == index ? replacement : slots[i].get();
                if (!snapshot) continue;
                const bool used = std::any_of(snapshot->dibs.begin(), snapshot->dibs.end(), [&](const DibSnapshot& d) {
                    return d.hbitmap == hbitmap && d.kind == entry.kind;
                });
                if (used) mask |= static_cast<LONG>(1U << i);
            }
            InterlockedExchange(&entry.slot_mask, mask);
            if (mask == 0 && InterlockedCompareExchange(&entry.delete_state, 0, 0) == dib_delete_deferred) {
                InterlockedExchange(&entry.delete_state, dib_delete_reclaim);
            }
        }
        return true;
    }
};

SnapshotEngine::SnapshotEngine() = default;
SnapshotEngine::~SnapshotEngine() = default;

bool SnapshotEngine::attach_session(std::uint32_t pid, std::uint32_t main_tid) {
    clear();
    if (session_) return false;
    auto session = std::make_unique<Session>();
    session->pid = pid;
    session->process.reset(OpenProcess(PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_VM_OPERATION |
                                       PROCESS_QUERY_INFORMATION | PROCESS_DUP_HANDLE | PROCESS_TERMINATE |
                                       SYNCHRONIZE, FALSE, pid));
    if (!session->process.valid()) return false;
    PSECURITY_DESCRIPTOR descriptor{};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;AU)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &descriptor, nullptr)) return false;
    SECURITY_ATTRIBUTES sa{sizeof(sa), descriptor, FALSE};
    session->request.reset(CreateEventW(&sa, TRUE, FALSE, barrier_req_name(pid).c_str()));
    session->parked.reset(CreateEventW(&sa, FALSE, FALSE, barrier_parked_name(pid).c_str()));
    session->ev_park_wake.reset(CreateEventW(&sa, TRUE, FALSE, barrier_park_wake_name(pid).c_str()));
    session->present_gate_go.reset(CreateEventW(&sa, TRUE, TRUE, present_gate_go_name(pid).c_str()));
    const HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0,
                                             sizeof(SavestateSharedState), savestate_shared_name(pid).c_str());
    const bool created_mapping = mapping && GetLastError() != ERROR_ALREADY_EXISTS;
    session->mapping.reset(mapping);
    LocalFree(descriptor);
    if (!session->request.valid() || !session->parked.valid() ||
        !session->ev_park_wake.valid() || !session->present_gate_go.valid() || !session->mapping.valid()) return false;
    session->shared = static_cast<SavestateSharedState*>(MapViewOfFile(
        session->mapping.get(), FILE_MAP_WRITE, 0, 0, sizeof(SavestateSharedState)));
    if (!session->shared) return false;
    if (created_mapping) std::memset(session->shared, 0, sizeof(SavestateSharedState));
    session->shared->version = savestate_shared_version;
    session->shared->main_tid = main_tid;
    if (main_tid) thread_domain_set(session->shared, main_tid, ThreadDomain::rollback);
    session_ = std::move(session);
    return true;
}

bool SnapshotEngine::target_exited() const {
    return session_ && WaitForSingleObject(session_->process.get(), 0) == WAIT_OBJECT_0;
}

void SnapshotEngine::clear() {
    if (has_commit_failure()) {
        if (!target_exited()) return;
        if (session_->held_suspended) session_->held_suspended->abandon();
        session_->commit_failed = false;
    }
    session_.reset();
}

bool SnapshotEngine::park_barrier(std::string& detail, std::uint32_t timeout_ms, HANDLE cancel) {
    if (!session_) {
        detail = "park_barrier missing session";
        return false;
    }
    auto* shared = session_->shared;
    const auto previous_deadline = GetTickCount64() + 400;
    while (InterlockedCompareExchange(&shared->barrier_ack_gen, 0, 0) !=
           InterlockedCompareExchange(&shared->barrier_done_gen, 0, 0)) {
        if (target_exited() || cancelled(cancel)) {
            detail = "park_barrier interrupted";
            return false;
        }
        if (GetTickCount64() >= previous_deadline) {
            detail = "park_barrier release timeout";
            return false;
        }
        Sleep(1);
    }
    if (cancelled(cancel) || target_exited()) {
        detail = "park_barrier interrupted";
        return false;
    }
    InterlockedExchange(&shared->park_result, 0);
    InterlockedExchange(&shared->park_threads, 0);
    ResetEvent(session_->ev_park_wake.get());
    ResetEvent(session_->parked.get());
    const LONG req_gen = InterlockedIncrement(&shared->barrier_req_gen);
    session_->last_barrier_gen_ = req_gen;
    const auto deadline = GetTickCount64() + timeout_ms;
    SetEvent(session_->request.get());
    HANDLE events[]{session_->parked.get(), session_->process.get(), cancel};
    for (;;) {
        const auto now = GetTickCount64();
        const DWORD wait = now >= deadline ? WAIT_TIMEOUT :
            WaitForMultipleObjects(cancel ? 3U : 2U, events, FALSE, static_cast<DWORD>(deadline - now));
        if (wait == WAIT_OBJECT_0) {
            if (InterlockedCompareExchange(&shared->barrier_ack_gen, 0, 0) != req_gen) continue;
            const LONG result = InterlockedCompareExchange(&shared->park_result, 0, 0);
            if (!result) return true;
            release_barrier();
            detail = std::format("park_barrier {} result={}", result == 1 ? "drain_failed" : "gate_timeout", result);
            return false;
        }
        const DWORD error = wait == WAIT_FAILED ? GetLastError() : 0;
        release_barrier();
        const auto reason = wait == WAIT_TIMEOUT ? "timeout" : wait == WAIT_OBJECT_0 + 1 ? "target_exited" :
                            wait == WAIT_OBJECT_0 + 2 ? "cancelled" : "error";
        detail = std::format("park_barrier wait={} result={:#x} err={}", reason, wait, error);
        log_line("savestate", std::format("pid={} {}", session_->pid, detail));
        return false;
    }
}

void SnapshotEngine::release_barrier() {
    if (!session_) return;
    auto* shared = session_->shared;
    ResetEvent(session_->request.get());
    ResetEvent(session_->ev_park_wake.get());
    InterlockedExchange(&shared->park_threads, 0);
    const auto deadline = GetTickCount64() + 200;
    while (InterlockedCompareExchange(&shared->barrier_ack_gen, 0, 0) == session_->last_barrier_gen_ &&
           InterlockedCompareExchange(&shared->barrier_done_gen, 0, 0) != session_->last_barrier_gen_ &&
           GetTickCount64() < deadline && !target_exited()) Sleep(1);
}

SnapshotEngine::OperationResult SnapshotEngine::save(std::size_t slot, std::int64_t virtual_qpc,
                                                      std::int64_t audio_virtual_qpc,
                                                      std::uint64_t cs_list_rva, HANDLE cancel) {
    const auto failure = [&](std::string_view stage, ErrorCode code, std::string message) -> OperationResult {
        log_line("savestate", std::format("save failed pid={} slot={} stage={} error={} detail={}",
                 session_ ? session_->pid : 0, slot + 1, stage, to_string(code), message));
        return {.error = code, .detail = std::move(message)};
    };
    if (!session_ || slot >= slot_count || !cs_list_rva)
        return failure("validate", ErrorCode::savestate_failed,
                       std::format("session={} slot={} cs_list={:#x}", session_ != nullptr, slot + 1, cs_list_rva));
    if (session_->commit_failed)
        return failure("validate", ErrorCode::savestate_commit_failed, "load another slot or terminate the target");
    const auto start = std::chrono::steady_clock::now();
    auto snapshot = std::make_unique<Snapshot>();
    snapshot->virtual_qpc = virtual_qpc;
    snapshot->audio_virtual_qpc = audio_virtual_qpc;
    snapshot->cs_list_rva = cs_list_rva;
    SuspendedThreads suspended;
    snapshot->target_is_wow64 = is_wow64_target(session_->process.get());
    std::vector<ModuleRange> mods;
    ErrorCode error{};
    std::string detail;
    if (!suspend_at_safepoint(session_->process.get(), session_->pid, session_->shared,
                              cs_list_rva, snapshot->target_is_wow64, suspended, mods, error, detail, cancel))
        return failure("suspend", error, std::move(detail));
    error = check_health_gate(session_->shared);
    if (error != ErrorCode::ok)
        return failure("health", error, health_detail(session_->shared));
    if (!take_snapshot(session_->process.get(), session_->shared, suspended, mods, *snapshot, detail))
        return failure("capture", ErrorCode::savestate_failed, std::move(detail));
    SYSTEMTIME now{};
    GetLocalTime(&now);
    const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
    const double size_mb = std::round(static_cast<double>(snapshot->bytes) * 10.0 / (1024.0 * 1024.0)) / 10.0;
    snapshot->info = {slot, true, size_mb, elapsed.count(),
                      std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", now.wYear, now.wMonth, now.wDay,
                                  now.wHour, now.wMinute, now.wSecond)};
    if (!session_->publish_pin_entries(slot, snapshot.get(), detail))
        return failure("publish", ErrorCode::savestate_pin_full, std::move(detail));
    session_->slots[slot].swap(snapshot);
    compact_alloc_entries(session_->shared);
    compact_thread_domains(session_->shared, suspended);
    session_->slots[slot]->info.last_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    const auto& info = session_->slots[slot]->info;
    const auto pin_count = InterlockedCompareExchange(&session_->shared->pin_count, 0, 0);
    const auto alloc_count = InterlockedCompareExchange(&session_->shared->alloc_live_count, 0, 0);
    suspended.resume();
    log_line("savestate", std::format("save {}: {:.1f} MB, {:.0f} ms, pins={}, allocs={}, health_flags={:#x}",
               slot + 1, info.size_mb, info.last_ms, pin_count, alloc_count, health_flags()));
    return {true, ErrorCode::ok, virtual_qpc, info.size_mb, info.last_ms, info.saved_at};
}

SnapshotEngine::OperationResult SnapshotEngine::load(std::size_t slot, HANDLE cancel) {
    if (!session_ || slot >= slot_count || !session_->slots[slot]) return {.error = ErrorCode::savestate_failed};
    auto& snapshot = *session_->slots[slot];
    const auto start = std::chrono::steady_clock::now();
    std::string first_error;
    ErrorCode error{};
    bool commit_started{};
    std::vector<ModuleRange> mods;
    std::unique_ptr<SuspendedThreads> local_suspended;
    SuspendedThreads* suspended{};
    const bool was_commit_failed = session_->commit_failed;
    bool safe_to_load{};
    if (was_commit_failed) {
        suspended = session_->held_suspended.get();
        if (suspended) {
            mods = enum_modules(session_->process.get());
            HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
            const auto q_thr = std::bit_cast<NtQueryInformationThreadFn>(GetProcAddress(ntdll, "NtQueryInformationThread"));
            safe_to_load = !mods.empty() &&
                collect_ownership(session_->process.get(), *suspended, session_->shared, mods, q_thr,
                                  snapshot.target_is_wow64, {&first_error});
        }
        if (!suspended || mods.empty()) {
            error = ErrorCode::savestate_failed;
            first_error = "held suspended state is unavailable";
        } else if (!safe_to_load) {
            error = ErrorCode::savestate_failed;
        }
    } else {
        // Allocate the owner before commit so retaining a failed load cannot allocate.
        local_suspended = std::make_unique<SuspendedThreads>();
        suspended = local_suspended.get();
        safe_to_load = suspend_at_safepoint(session_->process.get(), session_->pid, session_->shared,
                                            snapshot.cs_list_rva, snapshot.target_is_wow64, *suspended,
                                            mods, error, first_error, cancel);
    }
    const auto hold_failed_commit = [&] {
        if (local_suspended) session_->held_suspended = std::move(local_suspended);
        session_->commit_failed = true;
    };
    try {
        const bool ok = safe_to_load &&
            load_snapshot(session_->process.get(), session_->pid, slot, snapshot, session_->shared,
                          *suspended, mods, first_error, error, commit_started);
        auto& info = snapshot.info;
        info.last_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        OperationResult result{ok, ok ? ErrorCode::ok : error, snapshot.virtual_qpc,
                               info.size_mb, info.last_ms, info.saved_at, std::move(first_error)};
        auto message = std::format("load {}: {}, {:.1f} MB, {:.0f} ms health_flags={:#x}", slot + 1,
                                   ok ? "ok" : (commit_started ? "commit-failed" : "failed"),
                                   info.size_mb, info.last_ms, health_flags());
        if (!ok && !result.detail.empty()) message += std::format(", first={}", result.detail);
        log_line("savestate", message);
        if (!ok && commit_started) {
            hold_failed_commit();
        } else if (ok) {
            session_->shared->pending_audio_qpc = snapshot.audio_virtual_qpc;
            InterlockedExchange(&session_->shared->pending_audio_restore, 1);
            // Resume IPC now. Rollback threads still spin until HookClient releases the barrier.
            suspended->resume();
            session_->held_suspended.reset();
            session_->commit_failed = false;
        }
        return result;
    } catch (const std::bad_alloc&) {
        if (commit_started) hold_failed_commit();
        return {.error = commit_started ? ErrorCode::savestate_commit_failed : ErrorCode::savestate_failed,
                .detail = "out of memory"};
    }
}

bool SnapshotEngine::clear_slot(std::size_t slot, HANDLE cancel) {
    if (!session_ || slot >= slot_count) return false;
    if (!session_->slots[slot]) return true;
    SuspendedThreads local_suspended;
    std::string detail;
    if (session_->commit_failed) {
        if (!session_->held_suspended) return false;
    } else {
        std::vector<ModuleRange> mods;
        ErrorCode error{};
        const auto& snap = *session_->slots[slot];
        if (!suspend_at_safepoint(session_->process.get(), session_->pid, session_->shared,
                                  snap.cs_list_rva, snap.target_is_wow64, local_suspended, mods, error, detail,
                                  cancel)) return false;
    }
    if (!session_->publish_pin_entries(slot, nullptr, detail)) return false;
    session_->slots[slot].reset();
    return true;
}

std::array<SnapshotEngine::SlotInfo, SnapshotEngine::slot_count> SnapshotEngine::slot_info() const {
    std::array<SlotInfo, slot_count> info{};
    for (std::size_t i = 0; i < info.size(); ++i)
        info[i] = session_ && session_->slots[i] ? session_->slots[i]->info : SlotInfo{.index = i};
    return info;
}

std::uint32_t SnapshotEngine::health_flags() const {
    return session_ ? shared_get_health_flags(session_->shared) : 0;
}

std::uint64_t SnapshotEngine::sys_heap_peak_bytes() const { return 0; }

bool SnapshotEngine::has_commit_failure() const {
    return session_ && session_->commit_failed;
}

bool SnapshotEngine::enter_commit_failure(std::string& detail) {
    if (!session_) return false;
    session_->commit_failed = true;
    if (target_exited()) return false;
    session_->held_suspended = std::make_unique<SuspendedThreads>();
    std::string reason;
    if (session_->held_suspended->suspend(session_->pid, {&reason})) return true;
    detail += " (re-suspend failed: " + reason + ")";
    return false;
}

bool SnapshotEngine::terminate_target() {
    if (!session_) return false;
    if (!target_exited() && !TerminateProcess(session_->process.get(), ERROR_PROCESS_ABORTED)) return false;
    WaitForSingleObject(session_->process.get(), 2000);
    if (session_->held_suspended) session_->held_suspended->abandon();
    session_->commit_failed = false;
    session_.reset();
    return true;
}
} // namespace timetransle::controller
