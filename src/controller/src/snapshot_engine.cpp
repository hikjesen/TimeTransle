#include "snapshot_engine.hpp"
#include "timetransle/shared/log.hpp"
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
    bool is_wow64{};
    WOW64_CONTEXT wow_ctx{};
    CONTEXT ctx64{};
    std::uintptr_t start_addr{};
};

struct Snapshot {
    struct SavedFilePos {
        HANDLE handle{};
        DWORD volume_serial{};
        DWORD file_index_high{};
        DWORD file_index_low{};
        LARGE_INTEGER pos{};
    };
    std::vector<SavedFilePos> file_positions;
    std::int64_t virtual_qpc{};
    std::uint64_t cs_list_rva{};
    std::uint64_t cs_debug_slist_rva{};
    std::uint64_t sys_heap_base{};
    std::uint64_t sys_heap_size{};
    std::size_t bytes{};
    SnapshotEngine::SlotInfo info;
    bool target_is_wow64{};
    std::set<DWORD> all_tids_at_save;
    std::map<std::uintptr_t, std::uintptr_t> cs_owner_at_save; // list entry -> critical section
    std::map<std::uintptr_t, std::size_t> priv_alloc_spans;
    std::vector<SavedRegion> regions;
    std::vector<SavedThread> threads;

    bool in_sys_heap(std::uintptr_t address) const {
        return address - sys_heap_base < sys_heap_size;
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
                               r.filename == L"timetranslehook32.dll" || r.filename == L"timetranslehook64.dll";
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

struct SuspendedThreads {
    std::map<DWORD, HANDLE> handles;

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
                    handles.erase(handle);
                    continue;  // Thread exited between OpenThread and SuspendThread
                }
                static_cast<void>(thread.release());
                added = true;
            }
            if (!added) break;
        }
        for (const auto& [tid, th] : handles) {
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL;
            if (!GetThreadContext(th, &ctx)) return fail(GetLastError(), "GetThreadContext tid={}", tid);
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

    ~SuspendedThreads() { resume(); }
};

struct OsMemory {
    std::set<std::uintptr_t> alloc_bases;
    std::map<DWORD, std::uintptr_t> target_tebs;
    std::uintptr_t target_peb{};
};

bool collect_os_memory(HANDLE proc, const SuspendedThreads& threads, bool wow, OsMemory& os, LoadError fail = {}) {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    auto q_proc = std::bit_cast<NtQueryInformationProcessFn>(GetProcAddress(ntdll, "NtQueryInformationProcess"));
    auto q_thr = std::bit_cast<NtQueryInformationThreadFn>(GetProcAddress(ntdll, "NtQueryInformationThread"));
    const auto exclude = [&](std::uintptr_t address, LoadError on_error = {}) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQueryEx(proc, reinterpret_cast<void*>(address), &mbi, sizeof(mbi)))
            return on_error(GetLastError(), "VirtualQueryEx va={:#x}", address);
        if (!mbi.AllocationBase) return on_error(ERROR_INVALID_ADDRESS, "OS allocation va={:#x}", address);
        os.alloc_bases.insert(reinterpret_cast<std::uintptr_t>(mbi.AllocationBase));
        return true;
    };

    PROCESS_BASIC_INFORMATION pbi{};
    auto status = q_proc(proc, ProcessBasicInformation, &pbi, sizeof(pbi), nullptr);
    if (status != 0) return fail(GetLastError(), "NtQueryInformationProcess(PEB) status={:#x}", static_cast<ULONG>(status));
    if (!exclude(reinterpret_cast<std::uintptr_t>(pbi.PebBaseAddress), fail)) return false;
    os.target_peb = reinterpret_cast<std::uintptr_t>(pbi.PebBaseAddress);
    if (wow) {
        ULONG_PTR peb32 = 0;
        status = q_proc(proc, ProcessWow64Information, &peb32, sizeof(peb32), nullptr);
        if (status != 0) return fail(GetLastError(), "NtQueryInformationProcess(WOW64 PEB) status={:#x}", static_cast<ULONG>(status));
        if (!exclude(peb32, fail)) return false;
        os.target_peb = static_cast<std::uintptr_t>(peb32);
    }
    for (const auto& [tid, th] : threads.handles) {
        ThreadBasicInfo tbi{};
        if (q_thr(th, 0, &tbi, sizeof(tbi), nullptr) != 0 || !tbi.teb_base_address) continue;
        auto teb = reinterpret_cast<std::uintptr_t>(tbi.teb_base_address);
        if (!exclude(teb)) continue;
        if (wow) {
            teb += 0x2000;
            if (!exclude(teb)) continue;
        }
        os.target_tebs.emplace(tid, teb);
    }
    return exclude(0x7ffe0000, fail);  // KUSER_SHARED_DATA
}

void collect_thread_stack_bases(
    HANDLE proc, HANDLE th, bool target_is_wow64, std::set<std::uintptr_t>& out_bases) {
    CONTEXT ctx64{};
    ctx64.ContextFlags = CONTEXT_CONTROL;
    if (GetThreadContext(th, &ctx64) && ctx64.Rsp) {
        MEMORY_BASIC_INFORMATION smbi{};
        if (VirtualQueryEx(proc, reinterpret_cast<LPCVOID>(ctx64.Rsp), &smbi, sizeof(smbi)) == sizeof(smbi) &&
            smbi.AllocationBase) {
            out_bases.insert(reinterpret_cast<std::uintptr_t>(smbi.AllocationBase));
        }
    }
    if (target_is_wow64) {
        WOW64_CONTEXT wctx{};
        wctx.ContextFlags = WOW64_CONTEXT_CONTROL;
        if (Wow64GetThreadContext(th, &wctx) && wctx.Esp) {
            MEMORY_BASIC_INFORMATION smbi{};
            if (VirtualQueryEx(proc, reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(wctx.Esp)),
                               &smbi, sizeof(smbi)) == sizeof(smbi) && smbi.AllocationBase) {
                out_bases.insert(reinterpret_cast<std::uintptr_t>(smbi.AllocationBase));
            }
        }
    }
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

template<class Word>
bool capture_cs_owners(HANDLE proc, std::uintptr_t head, std::map<std::uintptr_t, std::uintptr_t>& out);

UniqueHandle duplicate_disk_handle(HANDLE proc, HANDLE handle) {
    HANDLE raw{};
    if (!DuplicateHandle(proc, handle, GetCurrentProcess(), &raw, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return UniqueHandle{};
    UniqueHandle dup(raw);
    if (GetFileType(dup.get()) != FILE_TYPE_DISK) return UniqueHandle{};
    return dup;
}

void capture_file_positions(HANDLE proc, HMODULE ntdll, Snapshot& snap) {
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
    std::vector<std::uint8_t> buffer(4096);
    for (int attempt = 0; attempt < 8; ++attempt) {
        ULONG needed{};
        const auto status = query_process(proc, static_cast<PROCESSINFOCLASS>(51), buffer.data(),
                                          static_cast<ULONG>(buffer.size()), &needed);
        if (status == static_cast<NTSTATUS>(0xc0000004U) || status == static_cast<NTSTATUS>(0xc0000023U)) {
            buffer.resize(needed > buffer.size() ? static_cast<std::size_t>(needed) + 4096 : buffer.size() * 2);
            continue;
        }
        if (status != 0 || buffer.size() < sizeof(Header)) return;
        const auto* header = reinterpret_cast<const Header*>(buffer.data());
        const auto* entries = reinterpret_cast<const Entry*>(header + 1);
        const auto max_entries = (buffer.size() - sizeof(Header)) / sizeof(Entry);
        const auto count = std::min<std::size_t>(header->number_of_handles, max_entries);
        for (std::size_t i = 0; i < count; ++i) {
            const auto& entry = entries[i];
            if (!(entry.granted_access & FILE_READ_DATA) ||
                (entry.granted_access & (FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE))) continue;
            auto dup = duplicate_disk_handle(proc, entry.handle_value);
            if (!dup.valid()) continue;
            IO_STATUS_BLOCK iosb{};
            ULONG mode{};
            if (query_file(dup.get(), &iosb, &mode, sizeof(mode), static_cast<FILE_INFORMATION_CLASS>(16)) != 0 ||
                !(mode & (0x10U | 0x20U))) continue;
            BY_HANDLE_FILE_INFORMATION info{};
            LARGE_INTEGER pos{};
            if (GetFileInformationByHandle(dup.get(), &info) && !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                SetFilePointerEx(dup.get(), LARGE_INTEGER{}, &pos, FILE_CURRENT)) {
                snap.file_positions.push_back({entry.handle_value, info.dwVolumeSerialNumber,
                                               info.nFileIndexHigh, info.nFileIndexLow, pos});
            }
        }
        return;
    }
}

void restore_file_positions(HANDLE proc, const Snapshot& snap) {
    for (const auto& f : snap.file_positions) {
        auto dup = duplicate_disk_handle(proc, f.handle);
        BY_HANDLE_FILE_INFORMATION info{};
        LARGE_INTEGER cur{};
        if (dup.valid() && GetFileInformationByHandle(dup.get(), &info) &&
            info.dwVolumeSerialNumber == f.volume_serial &&
            info.nFileIndexHigh == f.file_index_high && info.nFileIndexLow == f.file_index_low &&
            SetFilePointerEx(dup.get(), LARGE_INTEGER{}, &cur, FILE_CURRENT) && cur.QuadPart != f.pos.QuadPart)
            SetFilePointerEx(dup.get(), f.pos, nullptr, FILE_BEGIN);
    }
}

bool take_snapshot(HANDLE proc, DWORD pid, SuspendedThreads& suspended, Snapshot& snap) {
    snap.target_is_wow64 = is_wow64_target(proc);
    auto mods = enum_modules(proc);
    if (mods.empty()) return false;
    OsMemory os;
    if (!suspended.suspend(pid) || !collect_os_memory(proc, suspended, snap.target_is_wow64, os))
        return false;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    capture_file_positions(proc, ntdll, snap);
    auto q_thr = std::bit_cast<NtQueryInformationThreadFn>(GetProcAddress(ntdll, "NtQueryInformationThread"));

    auto& skip_alloc_bases = os.alloc_bases;
    skip_alloc_bases.insert(snap.sys_heap_base);
    for (const auto& [tid, th] : suspended.handles) {
        snap.all_tids_at_save.insert(tid);
        SavedThread st{};
        st.tid = tid;
        st.is_wow64 = snap.target_is_wow64;
        if (q_thr(th, 9, &st.start_addr, sizeof(st.start_addr), nullptr) != 0) continue;
        const auto* m = find_module(mods, st.start_addr);
        const bool is_sys = (m && m->is_windows_sys);
        if (is_sys) {
            collect_thread_stack_bases(proc, th, snap.target_is_wow64, skip_alloc_bases);
            continue;
        }

        if (st.is_wow64) {
            st.wow_ctx.ContextFlags = WOW64_CONTEXT_FULL | WOW64_CONTEXT_EXTENDED_REGISTERS;
            if (!Wow64GetThreadContext(th, &st.wow_ctx)) continue;
        } else {
            st.ctx64.ContextFlags = CONTEXT_FULL;
            if (!GetThreadContext(th, &st.ctx64)) continue;
        }
        snap.threads.push_back(st);
    }

    // Pass 1: record full reserved spans of every MEM_PRIVATE AllocationBase
    std::map<std::uintptr_t, std::size_t> spans;
    std::uintptr_t addr = 0;
    MEMORY_BASIC_INFORMATION mbi{};
    while (VirtualQueryEx(proc, reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == sizeof(mbi)) {
        const auto base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        const auto ab = reinterpret_cast<std::uintptr_t>(mbi.AllocationBase);
        if (mbi.Type == MEM_PRIVATE && ab != 0 && !skip_alloc_bases.count(ab) && !snap.in_sys_heap(base)) {
            const std::size_t end_off = (base + mbi.RegionSize) - ab;
            auto& span = spans[ab];
            if (end_off > span) span = end_off;
        }
        const auto next = base + mbi.RegionSize;
        if (next <= addr) break;
        addr = next;
    }

    // Include read-only and executable private pages (e.g. JIT code).
    addr = 0;
    while (VirtualQueryEx(proc, reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == sizeof(mbi)) {
        const auto base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        const auto alloc_base = reinterpret_cast<std::uintptr_t>(mbi.AllocationBase);
        if (mbi.State == MEM_COMMIT && !skip_alloc_bases.count(alloc_base) && !snap.in_sys_heap(base)) {
            bool take = false;
            if (mbi.Type == MEM_PRIVATE && is_readable_private_protect(mbi.Protect)) {
                take = true;
            } else if (mbi.Type == MEM_IMAGE && is_writable_protect(mbi.Protect)) {
                const auto* m = find_module(mods, base);
                if (m && !m->is_windows_sys) take = true;
            }
            if (take) {
                SavedRegion reg;
                reg.base = base;
                reg.alloc_base = alloc_base;
                reg.size = mbi.RegionSize;
                reg.protect = mbi.Protect;
                reg.type = mbi.Type;
                reg.data.resize(reg.size);
                SIZE_T read = 0;
                if (ReadProcessMemory(proc, mbi.BaseAddress, reg.data.data(), reg.size, &read) &&
                    read == reg.size) {
                    snap.bytes += reg.size;
                    snap.regions.push_back(std::move(reg));
                    if (auto span = spans.extract(alloc_base); !span.empty())
                        snap.priv_alloc_spans.insert(std::move(span));
                }
            }
        }
        const auto next = base + mbi.RegionSize;
        if (next <= addr) break;
        addr = next;
    }
    const auto base = target_ntdll_base(mods, snap.target_is_wow64);
    if (!base) return false;
    const auto head = base + snap.cs_list_rva;
    return snap.target_is_wow64
        ? capture_cs_owners<std::uint32_t>(proc, head, snap.cs_owner_at_save)
        : capture_cs_owners<std::uint64_t>(proc, head, snap.cs_owner_at_save);
}

struct FlsNode {
    std::uintptr_t address;
    std::vector<std::uint8_t> bytes;
};

// Build 26100 ntdll: detach post-save threads' FLS nodes cleanly (avoiding stale-heap destroy_fls on exit)
// and preserve live LIST_ENTRY links for surviving pre-save threads (updating ntdll sentinel if needed).
template<class Word>
bool capture_fls(HANDLE proc, const OsMemory& os, const Snapshot& snap,
                 const std::vector<ModuleRange>& mods,
                 std::vector<FlsNode>& nodes, std::vector<FlsNode>& teb_clears, LoadError fail) {
    constexpr auto offset = sizeof(Word) == 4 ? 0xfb4 : 0x17c8;
    std::map<Word, std::vector<std::uintptr_t>> node_teb_fields;
    std::set<Word> pre_save_nodes;
    std::set<Word> post_save_nodes;
    for (const auto& [tid, teb] : os.target_tebs) {
        Word data{};
        if (!ReadProcessMemory(proc, reinterpret_cast<void*>(teb + offset), &data, sizeof(data), nullptr))
            return fail(GetLastError(), "ReadProcessMemory(FLS) tid={} va={:#x} bytes={}", tid, teb + offset, sizeof(data));
        if (!snap.all_tids_at_save.count(tid)) {
            // Post-save transient threads have TLS pointers into rolled-back ProcessHeap/LdrpTlsHeap.
            // Suppress DLL_THREAD_DETACH / LdrpFreeTls / TlsExpansionSlots free when they later exit.
            constexpr std::uintptr_t tls_ptr_off = sizeof(Word) == 4 ? 0x002c : 0x0058;
            constexpr std::uintptr_t tls_exp_off = sizeof(Word) == 4 ? 0x0f94 : 0x1780;
            constexpr std::uintptr_t flags_off = sizeof(Word) == 4 ? 0x0fca : 0x17ee;
            teb_clears.push_back({teb + tls_ptr_off, std::vector<std::uint8_t>(sizeof(Word), 0)});
            teb_clears.push_back({teb + tls_exp_off, std::vector<std::uint8_t>(sizeof(Word), 0)});
            std::uint16_t flags{};
            if (ReadProcessMemory(proc, reinterpret_cast<void*>(teb + flags_off), &flags, sizeof(flags), nullptr)) {
                flags = static_cast<std::uint16_t>(flags | 0x2000U);
                std::vector<std::uint8_t> fb(sizeof(flags));
                std::memcpy(fb.data(), &flags, sizeof(flags));
                teb_clears.push_back({teb + flags_off, std::move(fb)});
            }
        }
        if (!data) continue;
        node_teb_fields[data].push_back(teb + offset);
        if (snap.all_tids_at_save.count(tid)) pre_save_nodes.insert(data);
        else post_save_nodes.insert(data);
    }
    if (node_teb_fields.empty()) return true;

    const Word start = node_teb_fields.begin()->first;
    struct RingEntry {
        Word addr;
        bool in_ntdll;
        bool detach;
        Word orig_flink;
        Word orig_blink;
    };
    std::vector<RingEntry> ring;
    Word addr = start, previous = 0, tail = 0;
    bool saw_head = false;
    std::set<Word> unseen;
    for (const auto& [n, _] : node_teb_fields) unseen.insert(n);

    for (unsigned count = 0; count < 4096; ++count) {
        const auto ptr = reinterpret_cast<void*>(static_cast<std::uintptr_t>(addr));
        Word links[2];
        if (!ReadProcessMemory(proc, ptr, links, sizeof(links), nullptr))
            return fail(GetLastError(), "ReadProcessMemory(FLS) va={:#x} bytes={}", addr, sizeof(links));
        if (count == 0) tail = links[1];
        else if (links[1] != previous) return fail(ERROR_INVALID_DATA, "FLS backlink va={:#x}", addr);

        const auto* module = find_module(mods, addr);
        const bool in_ntdll = module && module->filename == L"ntdll.dll";
        saw_head |= in_ntdll;
        const bool detach = !in_ntdll && post_save_nodes.count(addr) && !pre_save_nodes.count(addr);
        ring.push_back({addr, in_ntdll, detach, links[0], links[1]});
        unseen.erase(addr);
        previous = addr;
        addr = links[0];
        if (addr == start) {
            if (previous != tail || !saw_head || !unseen.empty())
                return fail(ERROR_INVALID_DATA, "FLS ring va={:#x}", start);
            // Build kept circular ring after detaching post-save nodes.
            std::vector<RingEntry> kept;
            kept.reserve(ring.size());
            for (const auto& e : ring) {
                if (e.detach) {
                    for (auto teb_field : node_teb_fields[e.addr]) {
                        teb_clears.push_back({teb_field, std::vector<std::uint8_t>(sizeof(Word), 0)});
                    }
                } else {
                    kept.push_back(e);
                }
            }
            if (kept.empty()) return fail(ERROR_INVALID_DATA, "FLS ring empty va={:#x}", start);
            const std::size_t k = kept.size();
            for (std::size_t idx = 0; idx < k; ++idx) {
                const Word new_flink = kept[(idx + 1) % k].addr;
                const Word new_blink = kept[(idx + k - 1) % k].addr;
                // Always write non-ntdll kept nodes (heap will be rolled back); write ntdll sentinel ONLY if links changed.
                if (!kept[idx].in_ntdll || new_flink != kept[idx].orig_flink || new_blink != kept[idx].orig_blink) {
                    Word out_links[2] = {new_flink, new_blink};
                    FlsNode fn{static_cast<std::uintptr_t>(kept[idx].addr), std::vector<std::uint8_t>(sizeof(out_links))};
                    std::memcpy(fn.bytes.data(), out_links, sizeof(out_links));
                    nodes.push_back(std::move(fn));
                }
            }
            return true;
        }
    }
    return fail(ERROR_INVALID_DATA, "FLS ring limit va={:#x}", addr);
}

// Preserve live ntdll RtlCriticalSectionList circular ring, detaching any post-save heap debug nodes
// (so rolled-back heap reuse cannot corrupt RtlCriticalSectionList across multiple loads).
template<class Word>
bool capture_cs_owners(HANDLE proc, std::uintptr_t head, std::map<std::uintptr_t, std::uintptr_t>& out) {
    const Word start = static_cast<Word>(head);
    Word addr = start, previous = 0, tail = 0;
    for (unsigned count = 0; count < 65536; ++count) {
        const auto ptr = reinterpret_cast<void*>(static_cast<std::uintptr_t>(addr));
        Word links[2];
        if (!ReadProcessMemory(proc, ptr, links, sizeof(links), nullptr)) return false;
        if (count == 0) tail = links[1];
        else if (links[1] != previous) return false;
        if (addr != start) {
            Word cs{};
            if (!ReadProcessMemory(proc, reinterpret_cast<void*>(addr - sizeof(Word)), &cs, sizeof(cs), nullptr))
                return false;
            out.emplace(addr, cs);
        }
        previous = addr;
        addr = links[0];
        if (addr == start) return previous == tail;
    }
    return false;
}

template<class Word>
bool capture_cs_list(HANDLE proc, const Snapshot& snap, const std::vector<ModuleRange>& mods,
                     std::uintptr_t head, std::vector<FlsNode>& nodes,
                     std::map<std::uintptr_t, std::uintptr_t>& unlinked_debug, LoadError fail) {
    struct RingEntry {
        Word addr;
        Word cs;
        bool in_ntdll;
        bool detach;
        Word orig_flink;
        Word orig_blink;
    };
    std::vector<RingEntry> ring;
    const Word start = static_cast<Word>(head);
    Word addr = start, previous = 0, tail = 0;
    bool saw_ntdll = false;
    // DebugInfo begins two pointer widths before ProcessLocksList on both architectures.
    for (const auto& [entry, cs] : snap.cs_owner_at_save)
        if (cs) unlinked_debug.emplace(cs, entry - 2 * sizeof(Word));
    for (unsigned count = 0; count < 65536; ++count) {
        const auto ptr = reinterpret_cast<void*>(static_cast<std::uintptr_t>(addr));
        Word links[2];
        if (!ReadProcessMemory(proc, ptr, links, sizeof(links), nullptr))
            return fail(GetLastError(), "ReadProcessMemory(CS links) va={:#x} bytes={}", addr, sizeof(links));
        if (count == 0) tail = links[1];
        else if (links[1] != previous) return fail(ERROR_INVALID_DATA, "CS backlink va={:#x}", addr);

        const auto* module = find_module(mods, addr);
        const bool in_ntdll = module && module->filename == L"ntdll.dll";
        saw_ntdll |= in_ntdll;
        Word cs{};
        if (addr != start && !ReadProcessMemory(proc, reinterpret_cast<void*>(addr - sizeof(Word)),
                                                &cs, sizeof(cs), nullptr))
            return fail(GetLastError(), "ReadProcessMemory(CS owner) va={:#x} bytes={}", addr - sizeof(Word), sizeof(cs));
        const auto saved = snap.cs_owner_at_save.find(addr);
        const bool same_owner = saved != snap.cs_owner_at_save.end() && saved->second == cs;
        if (same_owner) unlinked_debug.erase(cs);
        ring.push_back({addr, cs, in_ntdll, !in_ntdll && !same_owner, links[0], links[1]});
        previous = addr;
        addr = links[0];
        if (addr == start) {
            if (previous != tail || !saw_ntdll) return fail(ERROR_INVALID_DATA, "CS ring va={:#x}", head);
            std::vector<RingEntry> kept;
            kept.reserve(ring.size());
            for (const auto& e : ring) {
                if (e.detach) {
                    // A surviving critical section must not unlink its detached debug node a second time.
                    const Word cs_ptr = e.cs;
                    if (cs_ptr) {
                        const auto* cm = find_module(mods, cs_ptr);
                        if ((cm && cm->is_windows_sys) || snap.in_sys_heap(cs_ptr)) {
                            const Word no_dbg = static_cast<Word>(~Word(0));
                            FlsNode clear_dbg{static_cast<std::uintptr_t>(cs_ptr),
                                              std::vector<std::uint8_t>(sizeof(Word))};
                            std::memcpy(clear_dbg.bytes.data(), &no_dbg, sizeof(Word));
                            nodes.push_back(std::move(clear_dbg));
                        }
                    }
                } else {
                    kept.push_back(e);
                }
            }
            if (kept.empty()) return fail(ERROR_INVALID_DATA, "CS ring empty va={:#x}", head);
            const std::size_t k = kept.size();
            for (std::size_t idx = 0; idx < k; ++idx) {
                const Word new_flink = kept[(idx + 1) % k].addr;
                const Word new_blink = kept[(idx + k - 1) % k].addr;
                if (!kept[idx].in_ntdll || new_flink != kept[idx].orig_flink || new_blink != kept[idx].orig_blink) {
                    Word out_links[2] = {new_flink, new_blink};
                    FlsNode fn{static_cast<std::uintptr_t>(kept[idx].addr),
                               std::vector<std::uint8_t>(sizeof(out_links))};
                    std::memcpy(fn.bytes.data(), out_links, sizeof(out_links));
                    nodes.push_back(std::move(fn));
                }
            }
            return true;
        }
    }
    return fail(ERROR_INVALID_DATA, "CS ring limit va={:#x}", addr);
}

bool restore_fls_node(HANDLE proc, const FlsNode& node, LoadError fail) {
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

bool clear_cs_debug_slist(HANDLE proc, std::uintptr_t address, bool wow64, LoadError fail) {
    const auto size = wow64 ? sizeof(std::uint64_t) : sizeof(SLIST_HEADER);
    FlsNode node{address, std::vector<std::uint8_t>(size)};
    if (!ReadProcessMemory(proc, reinterpret_cast<void*>(address), node.bytes.data(), size, nullptr))
        return fail(GetLastError(), "ReadProcessMemory(CS debug list) va={:#x} bytes={}", address, size);
    if (wow64) {
        // WOW64 ntdll uses a side lock. Next and Depth precede the untouched CpuId word.
        std::fill_n(node.bytes.begin(), sizeof(std::uint32_t) + sizeof(std::uint16_t), std::uint8_t{});
    } else {
        SLIST_HEADER header;
        std::memcpy(&header, node.bytes.data(), sizeof(header));
        header.HeaderX64.Depth = 0;
        header.HeaderX64.Sequence += 2;  // Match the generation advance of a native push.
        header.HeaderX64.NextEntry = 0;
        std::memcpy(node.bytes.data(), &header, sizeof(header));
    }
    return restore_fls_node(proc, node, fail);
}

bool load_snapshot(HANDLE proc, DWORD pid, const Snapshot& snap, std::string& first_error) {
    const LoadError fail{&first_error};
    SuspendedThreads threads;
    OsMemory os;
    if (!threads.suspend(pid, fail) || !collect_os_memory(proc, threads, snap.target_is_wow64, os, fail))
        return false;
    auto& suspended = threads.handles;
    os.alloc_bases.insert(snap.sys_heap_base);

    std::set<std::uintptr_t> live_sys_stacks;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    auto q_thr = std::bit_cast<NtQueryInformationThreadFn>(GetProcAddress(ntdll, "NtQueryInformationThread"));
    auto mods = enum_modules(proc);
    if (mods.empty()) return fail(GetLastError(), "enum_modules pid={}", pid);
    std::set<DWORD> system_threads;
    for (const auto& [tid, th] : suspended) {
        std::uintptr_t start_addr = 0;
        if (q_thr(th, 9, &start_addr, sizeof(start_addr), nullptr) != 0) continue;
        const auto* m = find_module(mods, start_addr);
        if (m && m->is_windows_sys) {
            system_threads.insert(tid);
            collect_thread_stack_bases(proc, th, snap.target_is_wow64, live_sys_stacks);
        }
    }

    std::vector<std::uint8_t> cur_buf;
    SYSTEM_INFO sys{};
    GetSystemInfo(&sys);
    const std::uintptr_t mask = sys.dwAllocationGranularity - 1;

    std::vector<FlsNode> fls, fls_teb_clears;
    const bool captured = snap.target_is_wow64
        ? capture_fls<std::uint32_t>(proc, os, snap, mods, fls, fls_teb_clears, fail)
        : capture_fls<std::uint64_t>(proc, os, snap, mods, fls, fls_teb_clears, fail);
    if (!captured) return false;
    const auto ntdll_base = target_ntdll_base(mods, snap.target_is_wow64);
    if (!ntdll_base) return fail(ERROR_MOD_NOT_FOUND, "target_ntdll_base pid={}", pid);
    const auto cs_head = ntdll_base + snap.cs_list_rva;
    std::vector<FlsNode> cs_nodes;
    std::map<std::uintptr_t, std::uintptr_t> unlinked_debug;
    const bool captured_cs = snap.target_is_wow64
        ? capture_cs_list<std::uint32_t>(proc, snap, mods, cs_head, cs_nodes, unlinked_debug, fail)
        : capture_cs_list<std::uint64_t>(proc, snap, mods, cs_head, cs_nodes, unlinked_debug, fail);
    if (!captured_cs) return false;
    // Discard cached nodes before overwriting their heap storage. All target threads are suspended.
    if (!clear_cs_debug_slist(proc, ntdll_base + snap.cs_debug_slist_rva, snap.target_is_wow64, fail)) return false;
    for (const auto& reg : snap.regions) {
        if (os.alloc_bases.count(reg.alloc_base)) continue;
        const auto end = reg.base + reg.size;
        for (auto cur = reg.base; cur < end;) {
            MEMORY_BASIC_INFORMATION mbi{};
            auto addr = reinterpret_cast<void*>(cur);
            if (!VirtualQueryEx(proc, addr, &mbi, sizeof(mbi))) {
                fail(GetLastError(), "VirtualQueryEx va={:#x} bytes={}", cur, end - cur);
                break;
            }
            const auto memory_failure = [&](DWORD error, const char* op, std::uintptr_t va, std::size_t bytes) {
                fail(error, "{} va={:#x} bytes={} state={:#x} type={:#x} protect={:#x} saved_protect={:#x}",
                     op, va, bytes, mbi.State, mbi.Type, mbi.Protect, reg.protect);
            };
            const auto live_end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
            const auto next = std::min(end, live_end);
            const auto len = next - cur;
            const auto base = cur;
            cur = next;

            const auto ab = reinterpret_cast<std::uintptr_t>(mbi.AllocationBase);
            if (os.alloc_bases.count(ab) || snap.in_sys_heap(base)) continue;
            if (mbi.Type == MEM_IMAGE) {
                const auto* image = find_module(mods, base);
                if (image && image->is_windows_sys) continue;
            }
            if (reg.type == MEM_PRIVATE && live_sys_stacks.contains(ab)) continue;
            if (mbi.State == MEM_FREE) {
                const auto span = snap.priv_alloc_spans.find(reg.alloc_base);
                void* reservation = nullptr;
                if (reg.type == MEM_PRIVATE && span != snap.priv_alloc_spans.end() &&
                    !(reg.alloc_base & mask)) {
                    reservation = VirtualAllocEx(proc, reinterpret_cast<void*>(reg.alloc_base),
                                                 span->second, MEM_RESERVE, PAGE_NOACCESS);
                }
                if (!reservation) {
                    const auto start = base & ~mask;
                    const auto stop = std::min(live_end, (next + mask) & ~mask);
                    reservation = VirtualAllocEx(proc, reinterpret_cast<void*>(start), stop - start,
                                                 MEM_RESERVE, PAGE_NOACCESS);
                    if (!reservation) {
                        memory_failure(GetLastError(), "VirtualAllocEx(reserve)", start, stop - start);
                        // A live prefix can block the free tail of one granule.
                        if (base != start) cur = std::min(next, start + mask + 1);
                        continue;
                    }
                }
            }
            DWORD protect = mbi.Protect;
            if (mbi.State != MEM_COMMIT) {
                if (!VirtualAllocEx(proc, addr, len, MEM_COMMIT, PAGE_READWRITE)) {
                    memory_failure(GetLastError(), "VirtualAllocEx(commit)", base, len);
                    continue;
                }
                protect = PAGE_READWRITE;
            }
            cur_buf.resize(len);
            SIZE_T read = 0;
            bool readable = is_readable_private_protect(protect) &&
                ReadProcessMemory(proc, addr, cur_buf.data(), len, &read) && read == len;
            const auto* saved = reg.data.data() + (base - reg.base);
            const bool dirty = !readable || std::memcmp(cur_buf.data(), saved, len) != 0;
            DWORD old = 0;
            if (dirty && !is_writable_protect(protect)) {
                if (!VirtualProtectEx(proc, addr, len, PAGE_READWRITE, &old)) {
                    memory_failure(GetLastError(), "VirtualProtectEx(write)", base, len);
                    continue;
                }
                protect = PAGE_READWRITE;
                if (!readable)
                    readable = ReadProcessMemory(proc, addr, cur_buf.data(), len, &read) && read == len;
            }
            bool wrote = false;
            for (std::size_t off = 0; dirty && off < len; off += 0x1000) {
                const auto chunk = std::min<std::size_t>(0x1000, len - off);
                if (readable && std::memcmp(cur_buf.data() + off, saved + off, chunk) == 0) continue;
                SIZE_T written = 0;
                const BOOL success = WriteProcessMemory(proc, reinterpret_cast<void*>(base + off), saved + off, chunk, &written);
                if (!success || written != chunk)
                    memory_failure(success ? ERROR_PARTIAL_COPY : GetLastError(), "WriteProcessMemory", base + off, chunk);
                wrote |= written != 0;
            }
            // A restored CS can outlive its saved debug node. Only clear the
            // saved pointer in bytes actually selected for rollback.
            const auto width = snap.target_is_wow64 ? sizeof(std::uint32_t) : sizeof(std::uint64_t);
            for (auto it = unlinked_debug.lower_bound(base); it != unlinked_debug.end() && it->first < next; ++it) {
                const auto [cs, debug] = *it;
                if (next - cs >= width && std::memcmp(saved + (cs - base), &debug, width) == 0) {
                    restore_fls_node(proc, {cs, std::vector<std::uint8_t>(width, 0xff)}, fail);
                }
            }
            if (protect != reg.protect && !VirtualProtectEx(proc, addr, len, reg.protect, &old))
                memory_failure(GetLastError(), "VirtualProtectEx(restore)", base, len);
            if (wrote && is_exec_protect(reg.protect) && !FlushInstructionCache(proc, addr, len))
                memory_failure(GetLastError(), "FlushInstructionCache", base, len);
        }
    }
    for (const auto& node : fls) restore_fls_node(proc, node, fail);
    for (const auto& node : fls_teb_clears) restore_fls_node(proc, node, fail);
    for (const auto& node : cs_nodes) restore_fls_node(proc, node, fail);

    // A worker may retain live pointers in non-control registers even when IP and SP match.
    for (const auto& st : snap.threads) {
        auto it = suspended.find(st.tid);
        if (it == suspended.end() || system_threads.contains(st.tid)) continue;
        if (!(st.is_wow64 ? Wow64SetThreadContext(it->second, &st.wow_ctx)
                          : SetThreadContext(it->second, &st.ctx64)))
            fail(GetLastError(), "{} tid={}", st.is_wow64 ? "Wow64SetThreadContext" : "SetThreadContext", st.tid);
    }
    restore_file_positions(proc, snap);
    if (!first_error.empty()) return false;
    const DWORD wait = WaitForSingleObject(proc, 0);
    if (wait == WAIT_FAILED) return fail(GetLastError(), "WaitForSingleObject pid={}", pid);
    return wait == WAIT_TIMEOUT || fail(ERROR_PROCESS_ABORTED, "process exited pid={}", pid);
}
} // namespace

struct SnapshotEngine::Session {
    DWORD pid{};
    UniqueHandle process, request, parked, go, mapping;
    PinnedVaTable* pinned{};
    std::array<std::unique_ptr<Snapshot>, slot_count> slots{};

    ~Session() {
        if (pinned) {
            InterlockedExchange(&pinned->count, 0);
            UnmapViewOfFile(pinned);
        }
    }

    // Compute the proposed union before replacing a slot. A failed save keeps its old pins.
    bool publish_pinned_va(std::size_t index, const Snapshot* replacement) {
        std::set<std::uintptr_t> bases;
        for (std::size_t i = 0; i < slots.size(); ++i) {
            const auto* snapshot = i == index ? replacement : slots[i].get();
            if (snapshot)
                for (const auto& span : snapshot->priv_alloc_spans) bases.insert(span.first);
        }
        if (bases.size() > pinned_va_capacity) return false;
        InterlockedExchange(&pinned->count, 0);
        std::copy(bases.begin(), bases.end(), pinned->bases);
        InterlockedExchange(&pinned->count, static_cast<LONG>(bases.size()));
        return true;
    }
};

SnapshotEngine::SnapshotEngine() = default;
SnapshotEngine::~SnapshotEngine() = default;

bool SnapshotEngine::attach_session(std::uint32_t pid) {
    clear();
    auto session = std::make_unique<Session>();
    session->pid = pid;
    session->process.reset(OpenProcess(PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_VM_OPERATION |
                                       PROCESS_QUERY_INFORMATION | PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, pid));
    if (!session->process.valid()) return false;
    PSECURITY_DESCRIPTOR descriptor{};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;AU)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &descriptor, nullptr)) return false;
    SECURITY_ATTRIBUTES sa{sizeof(sa), descriptor, FALSE};
    session->request.reset(CreateEventW(&sa, TRUE, FALSE, barrier_req_name(pid).c_str()));
    session->parked.reset(CreateEventW(&sa, FALSE, FALSE, barrier_parked_name(pid).c_str()));
    session->go.reset(CreateEventW(&sa, TRUE, FALSE, barrier_go_name(pid).c_str()));
    session->mapping.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0,
                                              sizeof(PinnedVaTable), pinned_va_name(pid).c_str()));
    LocalFree(descriptor);
    if (!session->request.valid() || !session->parked.valid() ||
        !session->go.valid() || !session->mapping.valid()) return false;
    session->pinned = static_cast<PinnedVaTable*>(
        MapViewOfFile(session->mapping.get(), FILE_MAP_WRITE, 0, 0, sizeof(PinnedVaTable)));
    if (!session->pinned) return false;
    InterlockedExchange(&session->pinned->count, 0);
    session_ = std::move(session);
    return true;
}

void SnapshotEngine::clear() { session_.reset(); }

bool SnapshotEngine::park_barrier(std::uint32_t timeout_ms) {
    if (!session_) return false;
    ResetEvent(session_->go.get());
    ResetEvent(session_->parked.get());
    SetEvent(session_->request.get());
    HANDLE events[]{session_->parked.get(), session_->process.get()};
    return WaitForMultipleObjects(2, events, FALSE, timeout_ms) == WAIT_OBJECT_0;
}

void SnapshotEngine::release_barrier() {
    if (!session_) return;
    ResetEvent(session_->request.get());
    SetEvent(session_->go.get());
}

SnapshotEngine::OperationResult SnapshotEngine::save(std::size_t slot, std::int64_t virtual_qpc,
                                                      std::uint64_t cs_list_rva, std::uint64_t cs_debug_slist_rva,
                                                      std::uint64_t sys_heap_base, std::uint64_t sys_heap_size) {
    if (!session_ || slot >= slot_count || !cs_list_rva || !cs_debug_slist_rva || !sys_heap_base || !sys_heap_size)
        return {.error = ErrorCode::savestate_failed};
    const auto start = std::chrono::steady_clock::now();
    auto snapshot = std::make_unique<Snapshot>();
    snapshot->virtual_qpc = virtual_qpc;
    snapshot->cs_list_rva = cs_list_rva;
    snapshot->cs_debug_slist_rva = cs_debug_slist_rva;
    snapshot->sys_heap_base = sys_heap_base;
    snapshot->sys_heap_size = sys_heap_size;
    SuspendedThreads suspended;
    if (!take_snapshot(session_->process.get(), session_->pid, suspended, *snapshot))
        return {.error = ErrorCode::savestate_failed};
    SYSTEMTIME now{};
    GetLocalTime(&now);
    const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
    const double size_mb = std::round(static_cast<double>(snapshot->bytes) * 10.0 / (1024.0 * 1024.0)) / 10.0;
    snapshot->info = {slot, true, size_mb, elapsed.count(),
                      std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", now.wYear, now.wMonth, now.wDay,
                                  now.wHour, now.wMinute, now.wSecond)};
    if (!session_->publish_pinned_va(slot, snapshot.get())) return {.error = ErrorCode::savestate_failed};
    session_->slots[slot].swap(snapshot);
    suspended.resume();
    const auto& info = session_->slots[slot]->info;
    log_line("savestate", std::format("save {}: {:.1f} MB, {:.0f} ms", slot + 1, info.size_mb, info.last_ms));
    return {true, ErrorCode::ok, virtual_qpc, info.size_mb, info.last_ms, info.saved_at};
}

SnapshotEngine::OperationResult SnapshotEngine::load(std::size_t slot) {
    if (!session_ || slot >= slot_count || !session_->slots[slot]) return {.error = ErrorCode::savestate_failed};
    auto& snapshot = *session_->slots[slot];
    const auto start = std::chrono::steady_clock::now();
    std::string first_error;
    const auto ok = load_snapshot(session_->process.get(), session_->pid, snapshot, first_error);
    auto& info = snapshot.info;
    info.last_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    auto message = std::format("load {}: {}, {:.1f} MB, {:.0f} ms", slot + 1,
                               ok ? "ok" : "partial", info.size_mb, info.last_ms);
    if (!ok && !first_error.empty()) message += std::format(", first={}", first_error);
    log_line("savestate", message);
    return {ok, ok ? ErrorCode::ok : ErrorCode::savestate_failed, snapshot.virtual_qpc,
            info.size_mb, info.last_ms, info.saved_at};
}

bool SnapshotEngine::clear_slot(std::size_t slot) {
    if (!session_ || slot >= slot_count) return false;
    if (!session_->slots[slot]) return true;
    SuspendedThreads threads;
    if (!threads.suspend(session_->pid) || !session_->publish_pinned_va(slot, nullptr)) return false;
    threads.resume();
    session_->slots[slot].reset();
    return true;
}

std::array<SnapshotEngine::SlotInfo, SnapshotEngine::slot_count> SnapshotEngine::slot_info() const {
    std::array<SlotInfo, slot_count> info{};
    for (std::size_t i = 0; i < info.size(); ++i)
        info[i] = session_ && session_->slots[i] ? session_->slots[i]->info : SlotInfo{.index = i};
    return info;
}
} // namespace timetransle::controller
