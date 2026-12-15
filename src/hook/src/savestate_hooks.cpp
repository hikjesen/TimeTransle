#include "savestate_hooks.hpp"
#include "d3d11_bc7_decode.hpp"
#include "module_imports.hpp"
#include "timetransle/shared/win_handle.hpp"
#include "timetransle/shared/savestate_shared.hpp"

#include <MinHook.h>
#include <d3d9.h>
#include <d3d11.h>
#include <mmsystem.h>
#include <sddl.h>
#include <psapi.h>
#include <winternl.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cwchar>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <string_view>
#include <vector>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace timetransle::hook::savestate {
namespace {

using Microsoft::WRL::ComPtr;
using SleepFn = decltype(&Sleep);
SleepFn sleep_real{};
decltype(&GetTickCount64) tick_real{};
FreezeAudio freeze_audio{};
std::atomic<bool> enabled_{}, ready_{};
std::uint64_t list_rva{};
UniqueHandle ev_req, ev_parked, ev_park_wake, ev_present_gate_go, shared_map, watcher;
SavestateSharedState* shared{};
SRWLOCK park_lock = SRWLOCK_INIT;

using AllocateHeap = PVOID (NTAPI*)(PVOID, ULONG, SIZE_T);
using ReAllocateHeap = PVOID (NTAPI*)(PVOID, ULONG, PVOID, SIZE_T);
using FreeHeap = BOOLEAN (NTAPI*)(PVOID, ULONG, PVOID);
using SizeHeap = SIZE_T (NTAPI*)(PVOID, ULONG, PVOID);
PVOID (NTAPI* create_heap)(ULONG, PVOID, SIZE_T, SIZE_T, PVOID, PVOID){};
AllocateHeap alloc_heap{};
ReAllocateHeap realloc_heap{};
FreeHeap free_heap{};
SizeHeap size_heap{};
BOOLEAN (NTAPI* get_user_info_heap)(PVOID, ULONG, PVOID, PVOID*, PULONG){};
BOOLEAN (NTAPI* set_user_value_heap)(PVOID, ULONG, PVOID, PVOID){};
BOOLEAN (NTAPI* set_user_flags_heap)(PVOID, ULONG, PVOID, ULONG, ULONG){};
BOOLEAN (NTAPI* validate_heap)(PVOID, ULONG, LPCVOID){};
NTSTATUS (NTAPI* query_thread)(HANDLE, ULONG, PVOID, ULONG, PULONG){};
NTSTATUS (NTAPI* query_memory)(HANDLE, PVOID, ULONG, PVOID, SIZE_T, PSIZE_T){};
BOOLEAN (NTAPI* prefix_matches)(PCUNICODE_STRING, PCUNICODE_STRING, BOOLEAN){};

HANDLE g_rollback_heap{}, g_process_heap{};
std::uintptr_t self_base{}, self_end{};
DWORD thread_slot = TLS_OUT_OF_INDEXES, in_hook_slot = TLS_OUT_OF_INDEXES, heap_op_slot = TLS_OUT_OF_INDEXES;
char rollback_marker, system_marker, tool_marker, in_hook_marker;
// MemoryMappedFilenameInformation returns a counted string followed by its text.
struct MappedName {
    UNICODE_STRING name;
    wchar_t buffer[1024];
};
MappedName windows_path{};

struct HeapSegment {
    std::atomic<std::uintptr_t> base{}, end{};
};
HeapSegment g_rb_segments[2048];
std::atomic<std::size_t> segment_count{};
std::atomic<HANDLE> g_rb_private_heaps[128]{};

void forget_heap_base(std::uintptr_t base) noexcept {
    const auto count = segment_count.load();
    for (std::size_t i = 0; i < count; ++i) {
        auto& slot = g_rb_segments[i].base;
        auto expected = base;
        if (slot.load() == base) slot.compare_exchange_strong(expected, 0);
    }
    for (auto& heap : g_rb_private_heaps) {
        auto expected = reinterpret_cast<HANDLE>(base);
        if (heap.load() == expected) heap.compare_exchange_strong(expected, nullptr);
    }
}

void track_segment(std::uintptr_t base, SIZE_T size) noexcept {
    // VirtualFreeEx in the controller bypasses the target's release hook.
    for (std::size_t i = 0; i < std::size(g_rb_segments); ++i) {
        auto& segment = g_rb_segments[i];
        auto old = segment.base.load();
        if (old == 1 || (old && alloc_track_find(shared, old))) continue;
        // Claim the slot before publishing the new pair of bounds.
        if (!segment.base.compare_exchange_strong(old, 1)) continue;
        segment.end.store(base + size);
        segment.base.store(base);
        auto count = segment_count.load();
        while (count <= i && !segment_count.compare_exchange_weak(count, i + 1)) {}
        return;
    }
    shared_set_health_flag(shared, health_alloc_track_overflow);
}

bool is_rollback_block(const void* ptr) noexcept {
    if (!ptr) return false;
    const auto address = reinterpret_cast<std::uintptr_t>(ptr);
    const auto count = segment_count.load();
    for (std::size_t i = 0; i < count; ++i) {
        const auto& segment = g_rb_segments[i];
        const auto base = segment.base.load();
        if (base > 1 && address >= base && address < segment.end.load() &&
            base == segment.base.load() && alloc_track_find(shared, base)) return true;
    }
    return false;
}

bool is_rb_private_heap(HANDLE heap) noexcept {
    if (!heap || heap == g_process_heap) return false;
    for (const auto& entry : g_rb_private_heaps) {
        if (entry.load(std::memory_order_relaxed) == heap) return true;
    }
    return false;
}

bool track_heap(HANDLE heap, bool redirected) noexcept {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(heap, &mbi, sizeof(mbi)) || mbi.Type != MEM_PRIVATE) return false;
    const auto base = reinterpret_cast<std::uintptr_t>(mbi.AllocationBase);
    auto end = base;
    while (VirtualQuery(reinterpret_cast<void*>(end), &mbi, sizeof(mbi)) &&
           reinterpret_cast<std::uintptr_t>(mbi.AllocationBase) == base) end += mbi.RegionSize;
    if (!alloc_track_insert(shared, base, end - base)) return false;
    if (redirected) {
        track_segment(base, end - base);
        return true;
    }
    for (auto& entry : g_rb_private_heaps) {
        HANDLE empty{};
        if (entry.compare_exchange_strong(empty, heap)) return true;
    }
    return false;
}

bool prepare_heap() {
    if (g_rollback_heap) return true;
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    query_thread = std::bit_cast<decltype(query_thread)>(GetProcAddress(ntdll, "NtQueryInformationThread"));
    query_memory = std::bit_cast<decltype(query_memory)>(GetProcAddress(ntdll, "NtQueryVirtualMemory"));
    prefix_matches = std::bit_cast<decltype(prefix_matches)>(GetProcAddress(ntdll, "RtlPrefixUnicodeString"));
    MODULEINFO self{};
    if (!query_thread || !query_memory || !prefix_matches ||
        !K32GetModuleInformation(GetCurrentProcess(), reinterpret_cast<HMODULE>(&__ImageBase), &self, sizeof(self)) ||
        query_memory(GetCurrentProcess(), ntdll, 2, &windows_path, sizeof(windows_path), nullptr) < 0) return false;
    self_base = reinterpret_cast<std::uintptr_t>(self.lpBaseOfDll);
    self_end = self_base + self.SizeOfImage;
    // Drop System32 (or SysWOW64) and the filename, retaining the directory separator.
    auto& prefix = windows_path.name;
    unsigned separators = 0;
    while (prefix.Length != 0) {
        if (prefix.Buffer[prefix.Length / sizeof(wchar_t) - 1] == L'\\' && ++separators == 2) break;
        prefix.Length -= static_cast<USHORT>(sizeof(wchar_t));
    }
    if (!prefix.Length) return false;

    constexpr SIZE_T initial = sizeof(void*) == 8 ? 256 * 1024 : 128 * 1024;
    HANDLE heap = HeapCreate(0, initial, 0);
    if (!heap) return false;
    thread_slot = TlsAlloc();
    in_hook_slot = TlsAlloc();
    heap_op_slot = TlsAlloc();
    // Expansion slots can themselves allocate on first use inside a heap hook.
    if (thread_slot >= TLS_MINIMUM_AVAILABLE || in_hook_slot >= TLS_MINIMUM_AVAILABLE ||
        heap_op_slot >= TLS_MINIMUM_AVAILABLE || !track_heap(heap, true)) {
        if (thread_slot != TLS_OUT_OF_INDEXES) TlsFree(thread_slot);
        if (in_hook_slot != TLS_OUT_OF_INDEXES) TlsFree(in_hook_slot);
        if (heap_op_slot != TLS_OUT_OF_INDEXES) TlsFree(heap_op_slot);
        HeapDestroy(heap);
        return false;
    }
    g_process_heap = GetProcessHeap();
    g_rollback_heap = heap;
    shared->rollback_heap_handle = reinterpret_cast<std::uintptr_t>(heap);
    return true;
}

void* domain_marker(ThreadDomain domain) noexcept {
    switch (domain) {
        case ThreadDomain::rollback: return &rollback_marker;
        case ThreadDomain::system: return &system_marker;
        case ThreadDomain::tool: return &tool_marker;
        default: return nullptr;
    }
}

ThreadDomain marker_domain(const void* marker) noexcept {
    if (marker == &rollback_marker) return ThreadDomain::rollback;
    if (marker == &system_marker) return ThreadDomain::system;
    if (marker == &tool_marker) return ThreadDomain::tool;
    return ThreadDomain::unknown;
}

ThreadDomain classify_current_thread() noexcept {
    const DWORD last_error = GetLastError();
    if (const auto cached = marker_domain(TlsGetValue(thread_slot)); cached != ThreadDomain::unknown) {
        SetLastError(last_error);
        return cached;
    }

    const DWORD tid = GetCurrentThreadId();
    ThreadDomain domain = thread_domain_get(shared, tid);
    if (domain == ThreadDomain::unknown) {
        if (tid == shared->main_tid) {
            domain = ThreadDomain::rollback;
        } else {
            void* start{};
            if (query_thread(GetCurrentThread(), 9, &start, sizeof(start), nullptr) >= 0 && start) {
                const auto address = reinterpret_cast<std::uintptr_t>(start);
                if (address >= self_base && address < self_end) {
                    domain = ThreadDomain::tool;
                } else {
                    MappedName mapped;
                    if (query_memory(GetCurrentProcess(), start, 2, &mapped, sizeof(mapped), nullptr) >= 0 &&
                        prefix_matches(&windows_path.name, &mapped.name, TRUE)) {
                        domain = ThreadDomain::system;
                    } else {
                        domain = ThreadDomain::rollback;
                    }
                }
            } else {
                domain = ThreadDomain::rollback;
            }
        }
        thread_domain_set(shared, tid, domain);
    }
    TlsSetValue(thread_slot, domain_marker(domain));
    SetLastError(last_error);
    return domain;
}

enum class ModuleRole { allocator_wrapper, windows_sys, rollback_code };
struct CallerModule {
    ModuleRole role;
    bool legacy_crt{};
};
struct ModuleRange {
    std::uintptr_t base, end;
    CallerModule module;
};

SRWLOCK module_lock = SRWLOCK_INIT;
ModuleRange module_cache[512];
std::size_t module_count{};

CallerModule classify_module(UNICODE_STRING path) noexcept {
    const bool in_windows = prefix_matches(&windows_path.name, &path, TRUE) != FALSE;
    // Fold only ASCII path components, without invoking locale or CRT initialization.
    for (USHORT i = 0; i < path.Length / sizeof(wchar_t); ++i) {
        auto& c = path.Buffer[i];
        if (c >= L'A' && c <= L'Z') c += L'a' - L'A';
    }
    const std::wstring_view full(path.Buffer, path.Length / sizeof(wchar_t));
    const auto name = full.substr(full.find_last_of(L'\\') + 1);
    if (name.starts_with(L"msvcr") && name.ends_with(L".dll"))
        return {ModuleRole::allocator_wrapper, true};
    constexpr std::wstring_view wrappers[]{
        L"ntdll.dll", L"kernelbase.dll", L"kernel32.dll", L"ucrtbase.dll", L"ucrtbased.dll",
        L"vcruntime140.dll", L"vcruntime140_1.dll", L"vcruntime140d.dll", L"msvcp140.dll",
        L"msvcp140_1.dll", L"msvcp140_2.dll", L"msvcp140d.dll",
        L"timetranslehook32.dll", L"timetranslehook64.dll"};
    if (name.starts_with(L"api-ms-win-crt-") || std::ranges::find(wrappers, name) != std::end(wrappers))
        return {ModuleRole::allocator_wrapper};
    if ((name.starts_with(L"d3dx9_") || name.starts_with(L"d3dx10_") || name.starts_with(L"d3dx11_")) &&
        name.ends_with(L".dll")) return {ModuleRole::rollback_code};
    if (in_windows || full.find(L"\\programdata\\") != full.npos)
        return {ModuleRole::windows_sys};
    return {ModuleRole::rollback_code};
}

// Only touch the sorted array under this lock. DLL notifications hold the loader lock.
void invalidate_module(void* image) noexcept {
    const auto base = reinterpret_cast<std::uintptr_t>(image);
    AcquireSRWLockExclusive(&module_lock);
    auto* end = module_cache + module_count;
    auto* it = std::lower_bound(module_cache, end, base,
        [](const ModuleRange& m, auto value) { return m.base < value; });
    if (it != end && it->base == base) {
        std::move(it + 1, end, it);
        --module_count;
    }
    ReleaseSRWLockExclusive(&module_lock);
}

CallerModule resolve_module(void* pc) noexcept;

CallerModule caller_module(void* pc) noexcept {
    const auto address = reinterpret_cast<std::uintptr_t>(pc);
    AcquireSRWLockShared(&module_lock);
    const auto* after = std::upper_bound(module_cache, module_cache + module_count, address,
        [](auto value, const ModuleRange& m) { return value < m.base; });
    if (after != module_cache && address < after[-1].end) {
        const auto hit = after[-1].module;
        ReleaseSRWLockShared(&module_lock);
        return hit;
    }
    ReleaseSRWLockShared(&module_lock);
    return resolve_module(pc);
}

__declspec(noinline) CallerModule resolve_module(void* pc) noexcept {
    // A DLL may already be allocating in DllMain. Resolve it without loader APIs.
    MEMORY_BASIC_INFORMATION mbi{};
    if (query_memory(GetCurrentProcess(), pc, 0, &mbi, sizeof(mbi), nullptr) < 0)
        return {ModuleRole::windows_sys};
    if (mbi.Type != MEM_IMAGE) return {ModuleRole::rollback_code};
    MappedName mapped;
    if (query_memory(GetCurrentProcess(), pc, 2, &mapped, sizeof(mapped), nullptr) < 0)
        return {ModuleRole::windows_sys};
    const auto role = classify_module(mapped.name);
    const auto base = reinterpret_cast<std::uintptr_t>(mbi.AllocationBase);
    auto end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    while (query_memory(GetCurrentProcess(), reinterpret_cast<void*>(end), 0, &mbi, sizeof(mbi), nullptr) >= 0 &&
           reinterpret_cast<std::uintptr_t>(mbi.AllocationBase) == base) end += mbi.RegionSize;

    AcquireSRWLockExclusive(&module_lock);
    auto* last = module_cache + module_count;
    auto* pos = std::lower_bound(module_cache, last, base,
        [](const ModuleRange& m, auto value) { return m.base < value; });
    if (module_count < std::size(module_cache) && (pos == last || pos->base != base)) {
        std::move_backward(pos, last, last + 1);
        *pos = {base, end, role};
        ++module_count;
    }
    ReleaseSRWLockExclusive(&module_lock);
    return role;
}

__declspec(noinline) bool caller_is_rollback_code(void* first_ret_addr, bool require_legacy_crt = false) noexcept {
    const auto first = caller_module(first_ret_addr);
    if (require_legacy_crt && !first.legacy_crt) return false;
    if (first.role != ModuleRole::allocator_wrapper) return first.role == ModuleRole::rollback_code;
    void* frames[10];
    const auto count = RtlCaptureStackBackTrace(1, 10, frames, nullptr);
    for (USHORT i = 0; i < count; ++i) {
        const auto role = caller_module(frames[i]).role;
        if (role != ModuleRole::allocator_wrapper) return role == ModuleRole::rollback_code;
    }
    return false;
}

constexpr std::uintptr_t rollback_op = 1, private_op = 2, live_op = 4;

std::uintptr_t heap_op_flags() noexcept {
    const DWORD error = GetLastError();
    const auto flags = reinterpret_cast<std::uintptr_t>(TlsGetValue(heap_op_slot));
    SetLastError(error);
    return flags;
}

template<class Fn, class... Args>
PVOID with_heap_op(std::uintptr_t op, Fn fn, Args... args) {
    const auto previous = heap_op_flags();
    TlsSetValue(heap_op_slot, reinterpret_cast<void*>(op));
    __try {
        return fn(args...);
    } __finally {
        const DWORD error = GetLastError();
        TlsSetValue(heap_op_slot, reinterpret_cast<void*>(previous));
        SetLastError(error);
    }
}

PVOID NTAPI hooked_create_heap(ULONG flags, PVOID base, SIZE_T reserve, SIZE_T commit, PVOID lock, PVOID params) {
    if (!enabled_.load(std::memory_order_relaxed) || (heap_op_flags() & live_op) ||
        classify_current_thread() != ThreadDomain::rollback || !caller_is_rollback_code(_ReturnAddress()))
        return create_heap(flags, base, reserve, commit, lock, params);

    const auto heap = with_heap_op(private_op, create_heap, flags, base, reserve, commit, lock, params);
    if (heap && !track_heap(heap, false)) shared_set_health_flag(shared, health_alloc_track_overflow);
    return heap;
}

PVOID NTAPI hooked_alloc_heap(PVOID heap, ULONG flags, SIZE_T size) {
    if (!enabled_.load(std::memory_order_relaxed)) return alloc_heap(heap, flags, size);
    if (heap == g_rollback_heap) return with_heap_op(rollback_op, alloc_heap, heap, flags, size);
    if (is_rb_private_heap(heap)) return with_heap_op(private_op, alloc_heap, heap, flags, size);
    if (classify_current_thread() != ThreadDomain::rollback) return alloc_heap(heap, flags, size);
    // Keep re-entrant ntdll allocations (e.g. RtlpProcessHeapsInsert during RtlCreateHeap) live.
    if (heap_op_flags()) return with_heap_op(live_op, alloc_heap, heap, flags, size);
    if (caller_is_rollback_code(_ReturnAddress(), heap != g_process_heap))
        return with_heap_op(rollback_op, alloc_heap, g_rollback_heap, flags & ~HEAP_NO_SERIALIZE, size);
    // Keep growth of the live heap out of the VM whitelist even under a game frame.
    return with_heap_op(live_op, alloc_heap, heap, flags, size);
}

BOOLEAN NTAPI hooked_free_heap(PVOID heap, ULONG flags, PVOID ptr) {
    if (is_rollback_block(ptr)) return free_heap(g_rollback_heap, flags & ~HEAP_NO_SERIALIZE, ptr);
    return free_heap(heap, flags, ptr);
}

SIZE_T NTAPI hooked_size_heap(PVOID heap, ULONG flags, PVOID ptr) {
    if (is_rollback_block(ptr)) return size_heap(g_rollback_heap, flags & ~HEAP_NO_SERIALIZE, ptr);
    return size_heap(heap, flags, ptr);
}

BOOLEAN NTAPI hooked_get_user_info_heap(PVOID heap, ULONG flags, PVOID ptr, PVOID* value, PULONG user_flags) {
    if (is_rollback_block(ptr)) return get_user_info_heap(g_rollback_heap, flags & ~HEAP_NO_SERIALIZE, ptr, value, user_flags);
    return get_user_info_heap(heap, flags, ptr, value, user_flags);
}

BOOLEAN NTAPI hooked_set_user_value_heap(PVOID heap, ULONG flags, PVOID ptr, PVOID value) {
    if (is_rollback_block(ptr)) return set_user_value_heap(g_rollback_heap, flags & ~HEAP_NO_SERIALIZE, ptr, value);
    return set_user_value_heap(heap, flags, ptr, value);
}

BOOLEAN NTAPI hooked_set_user_flags_heap(PVOID heap, ULONG flags, PVOID ptr, ULONG reset, ULONG set) {
    if (is_rollback_block(ptr)) return set_user_flags_heap(g_rollback_heap, flags & ~HEAP_NO_SERIALIZE, ptr, reset, set);
    return set_user_flags_heap(heap, flags, ptr, reset, set);
}

BOOLEAN NTAPI hooked_validate_heap(PVOID heap, ULONG flags, LPCVOID ptr) {
    if (is_rollback_block(ptr)) return validate_heap(g_rollback_heap, flags & ~HEAP_NO_SERIALIZE, ptr);
    return validate_heap(heap, flags, ptr);
}

PVOID NTAPI hooked_realloc_heap(PVOID heap, ULONG flags, PVOID ptr, SIZE_T size) {
    if (is_rollback_block(ptr))
        return with_heap_op(rollback_op, realloc_heap, g_rollback_heap, flags & ~HEAP_NO_SERIALIZE, ptr, size);
    // RtlpReAllocateHeap must allocate any replacement from the original heap.
    return with_heap_op(is_rb_private_heap(heap) ? private_op : live_op, realloc_heap, heap, flags, ptr, size);
}

bool install_heap_hooks() {
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto queue = [ntdll]<class Fn>(const char* name, Fn detour, Fn& original) {
        const auto target = std::bit_cast<void*>(GetProcAddress(ntdll, name));
        if (!original && MH_CreateHook(target, std::bit_cast<void*>(detour),
                                       reinterpret_cast<void**>(&original)) != MH_OK) return false;
        return MH_QueueEnableHook(target) == MH_OK;
    };
    // Keep all trampolines even on partial apply. Routing starts only after the batch succeeds.
    return queue("RtlCreateHeap", hooked_create_heap, create_heap) &&
           queue("RtlAllocateHeap", hooked_alloc_heap, alloc_heap) &&
           queue("RtlReAllocateHeap", hooked_realloc_heap, realloc_heap) &&
           queue("RtlFreeHeap", hooked_free_heap, free_heap) &&
           queue("RtlSizeHeap", hooked_size_heap, size_heap) &&
           queue("RtlGetUserInfoHeap", hooked_get_user_info_heap, get_user_info_heap) &&
           queue("RtlSetUserValueHeap", hooked_set_user_value_heap, set_user_value_heap) &&
           queue("RtlSetUserFlagsHeap", hooked_set_user_flags_heap, set_user_flags_heap) &&
           queue("RtlValidateHeap", hooked_validate_heap, validate_heap) && MH_ApplyQueued() == MH_OK;
}

bool open_objects() {
    if (shared) return true;
    const auto pid = GetCurrentProcessId();
    PSECURITY_DESCRIPTOR descriptor{};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;AU)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &descriptor, nullptr)) return false;
    SECURITY_ATTRIBUTES sa{sizeof(sa), descriptor, FALSE};
    ev_req.reset(CreateEventW(&sa, TRUE, FALSE, barrier_req_name(pid).c_str()));
    ev_parked.reset(CreateEventW(&sa, FALSE, FALSE, barrier_parked_name(pid).c_str()));
    ev_park_wake.reset(CreateEventW(&sa, TRUE, FALSE, barrier_park_wake_name(pid).c_str()));
    ev_present_gate_go.reset(CreateEventW(&sa, TRUE, TRUE, present_gate_go_name(pid).c_str()));
    shared_map.reset(OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE,
                                      savestate_shared_name(pid).c_str()));
    LocalFree(descriptor);
    if (!ev_req.valid() || !ev_parked.valid() || !ev_park_wake.valid() || !ev_present_gate_go.valid() ||
        !shared_map.valid()) return false;
    // Detours can still be returning at disable. Keep their view and handles for process lifetime.
    auto* mapped = static_cast<SavestateSharedState*>(
        MapViewOfFile(shared_map.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(SavestateSharedState)));
    if (!mapped || mapped->version != savestate_shared_version) {
        if (mapped) UnmapViewOfFile(mapped);
        return false;
    }
    shared = mapped;
    return true;
}

struct ContentionProbe {
    CRITICAL_SECTION& cs;
    UniqueHandle started{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
};

DWORD WINAPI contend(void* context) {
    auto& probe = *static_cast<ContentionProbe*>(context);
    SetEvent(probe.started.get());
    EnterCriticalSection(&probe.cs);
    LeaveCriticalSection(&probe.cs);
    return 0;
}

PRTL_CRITICAL_SECTION_DEBUG contend_for_debug_info(CRITICAL_SECTION& cs) {
    ContentionProbe probe{cs};
    if (!probe.started.valid()) return nullptr;
    EnterCriticalSection(&probe.cs);
    UniqueHandle worker(CreateThread(nullptr, 0, contend, &probe, 0, nullptr));
    PRTL_CRITICAL_SECTION_DEBUG debug{};
    if (worker.valid()) {
        WaitForSingleObject(probe.started.get(), INFINITE);
        for (int poll = 0; poll < 100; ++poll) {
            debug = probe.cs.DebugInfo;
            if (debug && reinterpret_cast<std::intptr_t>(debug) != -1) break;
            debug = nullptr;
            sleep_real(2);
        }
    }
    LeaveCriticalSection(&probe.cs);
    if (worker.valid()) WaitForSingleObject(worker.get(), INFINITE);
    return debug;
}

std::uint64_t discover_list_rva() {
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    CRITICAL_SECTION cs;
    InitializeCriticalSection(&cs);
    std::uintptr_t rva{};
    if (const auto debug = contend_for_debug_info(cs)) {
        auto* node = debug->ProcessLocksList.Flink;
        for (int i = 0; node && node != &debug->ProcessLocksList && i < 65536; ++i) {
            HMODULE owner{};
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(node), &owner) && owner == ntdll) {
                rva = reinterpret_cast<std::uintptr_t>(node) - reinterpret_cast<std::uintptr_t>(ntdll);
                break;
            }
            if (!ReadProcessMemory(GetCurrentProcess(), node, &node, sizeof(node), nullptr)) break;
        }
    }
    DeleteCriticalSection(&cs);
    return rva;
}

using AllocateVirtualMemory = NTSTATUS (NTAPI*)(HANDLE, PVOID*, ULONG_PTR, PSIZE_T, ULONG, ULONG);
using FreeVirtualMemory = NTSTATUS (NTAPI*)(HANDLE, PVOID*, PSIZE_T, ULONG);
using CreateThreadEx = NTSTATUS (NTAPI*)(PHANDLE, ACCESS_MASK, PVOID, HANDLE, PVOID, PVOID,
                                         ULONG, SIZE_T, SIZE_T, SIZE_T, PVOID);
AllocateVirtualMemory allocate_virtual_memory{};
FreeVirtualMemory free_virtual_memory{};
CreateThreadEx create_thread_ex{};
decltype(&SleepConditionVariableSRW) sleep_srw{};
decltype(&SleepConditionVariableCS) sleep_cs{};
decltype(&WaitOnAddress) wait_on_address{};
decltype(&WakeByAddressAll) wake_by_address_all{};
decltype(&WaitForSingleObjectEx) wait_single{};
decltype(&WaitForMultipleObjectsEx) wait_multiple{};
decltype(&MsgWaitForMultipleObjectsEx) msg_wait{};
std::atomic<void*> g_wait_addrs[32]{};

struct HookScope {
    DWORD last_error{GetLastError()};
    bool nested{};
    HookScope() {
        nested = TlsGetValue(in_hook_slot) != nullptr;
        if (!nested) TlsSetValue(in_hook_slot, &in_hook_marker);
        SetLastError(last_error);
    }
    ~HookScope() {
        const DWORD exit_error = GetLastError();
        if (!nested) TlsSetValue(in_hook_slot, nullptr);
        SetLastError(exit_error);
    }
};

NTSTATUS NTAPI hooked_allocate_virtual_memory(HANDLE proc, PVOID* base, ULONG_PTR zero_bits,
                                               PSIZE_T size, ULONG type, ULONG protect) {
    HookScope scope;
    const PVOID requested_base = base ? *base : nullptr;
    const NTSTATUS status = allocate_virtual_memory(proc, base, zero_bits, size, type, protect);
    const bool new_reservation = (type & MEM_RESERVE) != 0 || (!requested_base && (type & MEM_COMMIT) != 0);
    if (enabled_.load() && proc == GetCurrentProcess() && status >= 0 && new_reservation &&
        base && *base && size && *size) {
        const auto op = heap_op_flags();
        const auto address = reinterpret_cast<std::uintptr_t>(*base);
        // A controller-released reservation may have just been reused by a different owner.
        forget_heap_base(address);
        if (op & rollback_op) {
            alloc_track_insert(shared, address, *size);
            track_segment(address, *size);
        } else if ((op & private_op) ||
                   (!scope.nested && !(op & live_op) && classify_current_thread() == ThreadDomain::rollback &&
                    caller_is_rollback_code(_ReturnAddress()))) {
            alloc_track_insert(shared, address, *size);
        }
    }
    return status;
}

NTSTATUS NTAPI hooked_free_virtual_memory(HANDLE proc, PVOID* base, PSIZE_T size, ULONG type) {
    HookScope scope;
    if (enabled_.load() && proc == GetCurrentProcess() && (type & MEM_RELEASE) && base && *base) {
        const auto address = reinterpret_cast<std::uintptr_t>(*base);
        if (auto* pin = pin_table_find(shared, address)) {
            SIZE_T zero{};
            const NTSTATUS status = free_virtual_memory(proc, base, size ? size : &zero, MEM_DECOMMIT);
            if (status >= 0) InterlockedExchange(&pin->state, static_cast<LONG>(pin_state_parked));
            return status;
        }
        const NTSTATUS status = free_virtual_memory(proc, base, size, type);
        if (status >= 0) {
            alloc_track_erase(shared, address);
            forget_heap_base(address);
        }
        return status;
    }
    return free_virtual_memory(proc, base, size, type);
}

bool is_crt_thread_trampoline(const UNICODE_STRING& path) noexcept {
    constexpr std::wstring_view suffixes[]{
        L"\\ucrtbase.dll", L"\\ucrtbased.dll", L"\\msvcrt.dll", L"\\msvcr120.dll",
        L"\\vcruntime140.dll"};
    const std::wstring_view name(path.Buffer, path.Length / sizeof(wchar_t));
    return std::any_of(std::begin(suffixes), std::end(suffixes), [name](std::wstring_view suffix) {
        return name.size() >= suffix.size() &&
               _wcsnicmp(name.data() + name.size() - suffix.size(), suffix.data(), suffix.size()) == 0;
    });
}

NTSTATUS NTAPI hooked_create_thread_ex(PHANDLE thread, ACCESS_MASK access, PVOID attributes,
                                        HANDLE proc, PVOID start, PVOID argument, ULONG flags,
                                        SIZE_T zero_bits, SIZE_T stack_size, SIZE_T maximum_stack_size,
                                        PVOID attribute_list) {
    ThreadDomain child_domain = ThreadDomain::unknown;
    bool start_suspended = false;
    if (enabled_.load() && proc == GetCurrentProcess()) {
        const ThreadDomain creator_domain = classify_current_thread();
        const auto address = reinterpret_cast<std::uintptr_t>(start);
        if (address >= self_base && address < self_end) {
            child_domain = ThreadDomain::tool;
        } else {
            MappedName mapped;
            if (start && query_memory(GetCurrentProcess(), start, 2, &mapped, sizeof(mapped), nullptr) >= 0 &&
                prefix_matches(&windows_path.name, &mapped.name, TRUE)) {
                const bool non_system_creator =
                    creator_domain == ThreadDomain::rollback || creator_domain == ThreadDomain::tool;
                child_domain = non_system_creator && is_crt_thread_trampoline(mapped.name)
                    ? ThreadDomain::rollback : ThreadDomain::system;
                start_suspended = child_domain == ThreadDomain::rollback && !(flags & 1U);
            } else {
                child_domain = ThreadDomain::rollback;
            }
        }
    }
    if (start_suspended) {
        flags |= 1U;
        access |= THREAD_SUSPEND_RESUME | THREAD_QUERY_LIMITED_INFORMATION;
    }
    const NTSTATUS status = create_thread_ex(thread, access, attributes, proc, start, argument, flags,
                                              zero_bits, stack_size, maximum_stack_size, attribute_list);
    if (status >= 0 && thread && *thread && child_domain != ThreadDomain::unknown) {
        const DWORD tid = GetThreadId(*thread);
        if (tid) thread_domain_set(shared, tid, child_domain);
        if (start_suspended) ResumeThread(*thread);
    }
    return status;
}

bool parking() noexcept {
    return InterlockedCompareExchange(&shared->park_threads, 0, 0) != 0;
}

// No TLS calls, OS waits or other Win32 operations while parked is published.
__declspec(noinline) void checkpoint_park_spin(DWORD tid) noexcept {
    thread_domain_set_parked(shared, tid, 1);
    while (InterlockedCompareExchange(&shared->park_threads, 0, 0) != 0 &&
           enabled_.load(std::memory_order_acquire)) {
        YieldProcessor();
    }
    thread_domain_set_parked(shared, tid, 0);
}

void checkpoint_park() noexcept {
    HookScope scope;
    const DWORD error = GetLastError();
    checkpoint_park_spin(GetCurrentThreadId());
    SetLastError(error);
}

struct WaitBudget {
    DWORD remaining;
    ULONGLONG anchor{tick_real()};

    DWORD slice() const noexcept { return std::min(remaining, 16UL); }

    void charge(DWORD waited) noexcept {
        if (remaining == INFINITE) return;
        const auto now = tick_real();
        const auto elapsed = std::max<ULONGLONG>(waited, now - anchor);
        remaining = elapsed >= remaining ? 0 : remaining - static_cast<DWORD>(elapsed);
        anchor = now;
    }
};

template<class Wait, class Unlock, class Lock>
BOOL wait_condition(DWORD ms, Wait wait, Unlock unlock, Lock lock) {
    if (!is_rollback_thread()) return wait(ms);
    WaitBudget budget{ms};
    for (;;) {
        if (parking()) {
            unlock();
            checkpoint_park();
            lock();
            // The predicate may have changed while we were out of the wait queue.
            return TRUE;
        }
        const DWORD slice = budget.slice();
        if (wait(slice)) return TRUE;
        if (GetLastError() != ERROR_TIMEOUT) return FALSE;
        budget.charge(slice);
        if (!budget.remaining && !parking()) {
            SetLastError(ERROR_TIMEOUT);
            return FALSE;
        }
    }
}

BOOL WINAPI hooked_sleep_srw(PCONDITION_VARIABLE cv, PSRWLOCK lock, DWORD ms, ULONG flags) {
    const bool reader = (flags & CONDITION_VARIABLE_LOCKMODE_SHARED) != 0;
    return wait_condition(ms, [&](DWORD slice) { return sleep_srw(cv, lock, slice, flags); },
        [&] { if (reader) ReleaseSRWLockShared(lock); else ReleaseSRWLockExclusive(lock); },
        [&] { if (reader) AcquireSRWLockShared(lock); else AcquireSRWLockExclusive(lock); });
}

BOOL WINAPI hooked_sleep_cs(PCONDITION_VARIABLE cv, PCRITICAL_SECTION lock, DWORD ms) {
    return wait_condition(ms, [&](DWORD slice) { return sleep_cs(cv, lock, slice); },
        [&] { LeaveCriticalSection(lock); }, [&] { EnterCriticalSection(lock); });
}

struct WaitAddress {
    std::atomic<void*>* slot{};
    explicit WaitAddress(volatile void* address) {
        for (auto& entry : g_wait_addrs) {
            void* empty{};
            if (entry.compare_exchange_strong(empty, const_cast<void*>(address))) {
                slot = &entry;
                break;
            }
        }
    }
    ~WaitAddress() { if (slot) slot->store(nullptr); }
};

void wake_all_wait_addresses() noexcept {
    for (auto& entry : g_wait_addrs)
        if (void* address = entry.load()) wake_by_address_all(address);
}

BOOL WINAPI hooked_wait_on_address(volatile void* address, void* compare, SIZE_T size, DWORD ms) {
    if (!is_rollback_thread()) return wait_on_address(address, compare, size, ms);
    {
        WaitAddress registration(address);
        WaitBudget budget{ms};
        while (!parking()) {
            const DWORD slice = budget.slice();
            const BOOL ok = wait_on_address(address, compare, size, slice);
            if (!ok && GetLastError() != ERROR_TIMEOUT) return FALSE;
            if (parking()) break;
            if (ok) return TRUE;
            budget.charge(slice);
            if (!budget.remaining) {
                SetLastError(ERROR_TIMEOUT);
                return FALSE;
            }
        }
    }
    // Neither the PEB wait node nor the live registration may cross a restore.
    checkpoint_park();
    return TRUE;
}

bool internal_event(HANDLE handle) noexcept {
    return handle == ev_req.get() || handle == ev_parked.get() ||
           handle == ev_park_wake.get() || handle == ev_present_gate_go.get();
}

template<class Original, class Extended>
DWORD wait_handles(DWORD count, const HANDLE* handles, DWORD ms, bool append, bool messages,
                   Original original, Extended extended) {
    if (parking()) checkpoint_park();
    WaitBudget budget{ms};
    HANDLE combined[MAXIMUM_WAIT_OBJECTS];
    if (append) {
        if (count) std::copy_n(handles, count, combined);
        combined[count] = ev_park_wake.get();
    }
    for (;;) {
        if (append) {
            const DWORD result = extended(combined, budget.remaining);
            if (result == WAIT_FAILED) return original(budget.remaining);
            if (messages && result == WAIT_OBJECT_0 + count + 1) return WAIT_OBJECT_0 + count;
            if (result != WAIT_OBJECT_0 + count) return result;
            budget.charge(0);
        } else {
            const DWORD slice = budget.slice();
            const DWORD result = original(slice);
            if (result != WAIT_TIMEOUT) return result;
            budget.charge(slice);
        }
        if (parking()) {
            checkpoint_park();
            budget.anchor = tick_real();
        }
        if (!budget.remaining) return WAIT_TIMEOUT;
    }
}

DWORD WINAPI hooked_msg_wait(DWORD count, const HANDLE* handles, DWORD ms, DWORD mask, DWORD flags) {
    const auto original = [&](DWORD timeout) { return msg_wait(count, handles, timeout, mask, flags); };
    if (!ms || !is_rollback_thread()) return original(ms);
    const bool append = !(flags & MWMO_WAITALL) && count < MAXIMUM_WAIT_OBJECTS - 1 && (!count || handles);
    return wait_handles(count, handles, ms, append, true, original,
        [&](const HANDLE* list, DWORD timeout) { return msg_wait(count + 1, list, timeout, mask, flags); });
}

DWORD WINAPI hooked_wait_single(HANDLE handle, DWORD ms, BOOL alertable) {
    const auto original = [&](DWORD timeout) { return wait_single(handle, timeout, alertable); };
    if (!ms || !is_rollback_thread() || internal_event(handle)) return original(ms);
    return wait_handles(1, &handle, ms, ms > 16, false, original,
        [&](const HANDLE* list, DWORD timeout) { return wait_multiple(2, list, FALSE, timeout, alertable); });
}

DWORD WINAPI hooked_wait_multiple(DWORD count, const HANDLE* handles, BOOL all, DWORD ms, BOOL alertable) {
    const auto original = [&](DWORD timeout) { return wait_multiple(count, handles, all, timeout, alertable); };
    if (!ms || !is_rollback_thread() || !count || !handles || count > MAXIMUM_WAIT_OBJECTS ||
        std::any_of(handles, handles + count, internal_event)) return original(ms);
    return wait_handles(count, handles, ms, !all && count < MAXIMUM_WAIT_OBJECTS, false, original,
        [&](const HANDLE* list, DWORD timeout) { return wait_multiple(count + 1, list, FALSE, timeout, alertable); });
}

bool install_msg_wait(HMODULE user32) {
    return install_hook(std::bit_cast<void*>(GetProcAddress(user32, "MsgWaitForMultipleObjectsEx")),
                        hooked_msg_wait, msg_wait);
}

bool install_system_hooks() {
    const auto kernel_proc = [](const char* name) {
        auto fn = GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), name);
        if (!fn) fn = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name);
        return std::bit_cast<void*>(fn);
    };
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    auto allocate_fn = GetProcAddress(ntdll, "NtAllocateVirtualMemory");
    auto free_fn = GetProcAddress(ntdll, "NtFreeVirtualMemory");
    auto create_thread_fn = GetProcAddress(ntdll, "NtCreateThreadEx");
    const auto user32 = GetModuleHandleW(L"user32.dll");
    wake_by_address_all = std::bit_cast<decltype(wake_by_address_all)>(kernel_proc("WakeByAddressAll"));
    return wake_by_address_all &&
           install_hook(std::bit_cast<void*>(allocate_fn), hooked_allocate_virtual_memory, allocate_virtual_memory) &&
           install_hook(std::bit_cast<void*>(free_fn), hooked_free_virtual_memory, free_virtual_memory) &&
           install_hook(std::bit_cast<void*>(create_thread_fn), hooked_create_thread_ex, create_thread_ex) &&
           install_hook(kernel_proc("SleepConditionVariableSRW"), hooked_sleep_srw, sleep_srw) &&
           install_hook(kernel_proc("SleepConditionVariableCS"), hooked_sleep_cs, sleep_cs) &&
           install_hook(kernel_proc("WaitOnAddress"), hooked_wait_on_address, wait_on_address) &&
           install_hook(kernel_proc("WaitForMultipleObjectsEx"), hooked_wait_multiple, wait_multiple) &&
           install_hook(kernel_proc("WaitForSingleObjectEx"), hooked_wait_single, wait_single) &&
           (!user32 || install_msg_wait(user32));
}

bool park_requested() {
    return WaitForSingleObject(ev_req.get(), 0) == WAIT_OBJECT_0;
}

bool wait_for_blits() {
    const auto start = tick_real();
    while (InterlockedCompareExchange(&shared->in_flight_blt, 0, 0) != 0) {
        if (tick_real() - start >= 500) return false;
        sleep_real(1);
    }
    return true;
}

void open_present_gate() {
    InterlockedExchange(&shared->present_gate_closing, 0);
    SetEvent(ev_present_gate_go.get());
}

template<class Drain>
void park_at_clean_boundary(Drain&& drain) {
    if (!is_rollback_thread() || !TryAcquireSRWLockExclusive(&park_lock)) return;
    if (!park_requested() || shared->present_gate_closing || shared->park_result) {
        ReleaseSRWLockExclusive(&park_lock);
        maybe_park_if_requested();
        return;
    }
    const auto fail = [](LONG result) {
        InterlockedExchange(&shared->park_result, result);
        SetEvent(ev_parked.get());
        ReleaseSRWLockExclusive(&park_lock);
    };
    // The renderer may need StretchBlt to complete its drain.
    if (!drain()) return fail(1);
    if (!wait_for_blits()) {
        open_present_gate();
        return fail(2);
    }
    InterlockedExchange(&shared->present_gate_closing, 1);
    ResetEvent(ev_present_gate_go.get());
    if (!wait_for_blits()) {
        open_present_gate();
        return fail(2);
    }
    freeze_audio(true);
    InterlockedExchange(&shared->park_result, 0);
    InterlockedExchange(&shared->park_threads, 1);
    SetEvent(ev_park_wake.get());
    wake_all_wait_addresses();
    // The controller may have timed out while drain() was still running.
    if (park_requested()) {
        HANDLE handles[256];
        const auto count = GetProcessHeaps(static_cast<DWORD>(std::size(handles)), handles);
        if (!count || count > std::size(handles)) {
            shared_set_health_flag(shared, health_alloc_track_overflow);
        } else {
            for (DWORD i = 0; i < count; ++i)
                shared->live_heaps[i] = reinterpret_cast<std::uintptr_t>(handles[i]);
            InterlockedExchange(&shared->live_heap_count, static_cast<LONG>(count));
        }
        SetEvent(ev_parked.get());
    } else {
        ResetEvent(ev_park_wake.get());
        InterlockedExchange(&shared->park_threads, 0);
        freeze_audio(false);
        open_present_gate();
        ReleaseSRWLockExclusive(&park_lock);
        return;
    }
    ReleaseSRWLockExclusive(&park_lock);
    checkpoint_park();
    freeze_audio(false);
    open_present_gate();
}

using Present9 = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using Present9Ex = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9Ex*, const RECT*, const RECT*, HWND, const RGNDATA*, DWORD);
using Present11 = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
Present9 present9{};
Present9Ex present9ex{};
Present11 present11{};
decltype(&SwapBuffers) swap_buffers{};
using GlFinish = void (APIENTRY*)();
GlFinish gl_finish{};

bool drain_d3d9(IDirect3DDevice9* device) {
    ComPtr<IDirect3DQuery9> query;
    if (FAILED(device->CreateQuery(D3DQUERYTYPE_EVENT, &query)) || FAILED(query->Issue(D3DISSUE_END)))
        return false;
    BOOL done{};
    for (int i = 0; i < 500; ++i) {
        const auto result = query->GetData(&done, sizeof(done), D3DGETDATA_FLUSH);
        if (result != S_FALSE) return result == S_OK;
        sleep_real(1);
    }
    return false;
}

bool drain_d3d11(IDXGISwapChain* chain) {
    ComPtr<ID3D11Device> device;
    if (FAILED(chain->GetDevice(IID_PPV_ARGS(device.GetAddressOf())))) return false;
    ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    if (!ctx) return false;
    const D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
    ComPtr<ID3D11Query> query;
    if (FAILED(device->CreateQuery(&desc, &query))) return false;
    ctx->End(query.Get());
    BOOL done{};
    for (int i = 0; i < 500; ++i) {
        const auto result = ctx->GetData(query.Get(), &done, sizeof(done), 0);
        if (result != S_FALSE) return result == S_OK;
        sleep_real(1);
    }
    return false;
}

HRESULT STDMETHODCALLTYPE hooked_present9(IDirect3DDevice9* self, const RECT* src, const RECT* dst,
                                           HWND wnd, const RGNDATA* dirty) {
    if (enabled_.load() && park_requested()) park_at_clean_boundary([&] { return drain_d3d9(self); });
    return present9(self, src, dst, wnd, dirty);
}

HRESULT STDMETHODCALLTYPE hooked_present9ex(IDirect3DDevice9Ex* self, const RECT* src, const RECT* dst,
                                             HWND wnd, const RGNDATA* dirty, DWORD flags) {
    if (enabled_.load() && park_requested()) park_at_clean_boundary([&] { return drain_d3d9(self); });
    return present9ex(self, src, dst, wnd, dirty, flags);
}

HRESULT STDMETHODCALLTYPE hooked_present11(IDXGISwapChain* chain, UINT interval, UINT flags) {
    if (enabled_.load() && park_requested()) park_at_clean_boundary([&] { return drain_d3d11(chain); });
    return present11(chain, interval, flags);
}

BOOL WINAPI hooked_swap_buffers(HDC dc) {
    if (enabled_.load() && park_requested()) {
        park_at_clean_boundary([] {
            gl_finish();
            return true;
        });
    }
    return swap_buffers(dc);
}

bool module_name_is(PCUNICODE_STRING name, const wchar_t* expected) noexcept {
    const auto expected_length = std::wcslen(expected);
    return name && name->Buffer && static_cast<std::size_t>(name->Length) ==
           expected_length * sizeof(wchar_t) &&
           _wcsnicmp(name->Buffer, expected, expected_length) == 0;
}

using MidiOutOpen = MMRESULT (WINAPI*)(LPHMIDIOUT, UINT, DWORD_PTR, DWORD_PTR, DWORD);
MidiOutOpen midi_out_open{};

MMRESULT WINAPI hooked_midi_out_open(LPHMIDIOUT output, UINT device, DWORD_PTR callback,
                                     DWORD_PTR instance, DWORD flags) {
    if (enabled_.load()) shared_set_health_flag(shared, health_midi_active);
    return midi_out_open(output, device, callback, instance, flags);
}

using AlcOpenDevice = void* (__cdecl*)(const char*);
AlcOpenDevice alc_open_device{};

void* __cdecl hooked_alc_open_device(const char*) {
    return alc_open_device(nullptr);
}

using StretchBltFn = BOOL (WINAPI*)(HDC, int, int, int, int, HDC, int, int, int, int, DWORD);
using CreateDibSectionFn = HBITMAP (WINAPI*)(HDC, const BITMAPINFO*, UINT, VOID**, HANDLE, DWORD);
using DeleteObjectFn = BOOL (WINAPI*)(HGDIOBJ);
using CreateCompatibleDcFn = HDC (WINAPI*)(HDC);
using DeleteDcFn = BOOL (WINAPI*)(HDC);
StretchBltFn lvp_stretch_blt{};
CreateDibSectionFn lvp_create_dib_section{};
DeleteObjectFn lvp_delete_object{};
CreateCompatibleDcFn lvp_create_compatible_dc{};
DeleteDcFn lvp_delete_dc{};
std::atomic<bool> lvp_patch_started{};

void drain_reclaimable_dibs() {
    if (!shared) return;
    // Delete DCs before bitmaps so bitmaps are deselected cleanly.
    for (const std::uint32_t pass_kind : {dib_kind_dc, dib_kind_bitmap}) {
        for (auto& entry : shared->dib_entries) {
            const LONG64 handle = _InterlockedCompareExchange64(&entry.hbitmap, 0, 0);
            if (!handle || entry.kind != pass_kind) continue;
            if (InterlockedCompareExchange(&entry.delete_state, dib_delete_claiming, dib_delete_reclaim) !=
                dib_delete_reclaim) continue;
            const auto raw = static_cast<std::uintptr_t>(handle);
            entry.bits = 0;
            entry.size = 0;
            entry.kind = 0;
            InterlockedExchange(&entry.slot_mask, 0);
            InterlockedExchange(&entry.delete_state, dib_delete_live);
            _InterlockedCompareExchange64(&entry.hbitmap, 0, handle);
            if (pass_kind == dib_kind_dc && lvp_delete_dc)
                lvp_delete_dc(reinterpret_cast<HDC>(raw));
            else if (pass_kind == dib_kind_bitmap && lvp_delete_object)
                lvp_delete_object(reinterpret_cast<HGDIOBJ>(raw));
        }
    }
}

BOOL WINAPI hooked_lvp_stretch_blt(HDC destination, int x, int y, int width, int height,
                                   HDC source, int source_x, int source_y, int source_width,
                                   int source_height, DWORD operation) {
    drain_reclaimable_dibs();
    const HANDLE gates[]{ev_present_gate_go.get(), ev_park_wake.get()};
    for (;;) {
        if (enabled_.load(std::memory_order_acquire) &&
            InterlockedCompareExchange(&shared->present_gate_closing, 0, 0) != 0) {
            if (!parking()) wait_multiple(2, gates, FALSE, 5000, FALSE);
            maybe_park_if_requested();
            continue;
        }
        InterlockedIncrement(&shared->in_flight_blt);
        if (enabled_.load(std::memory_order_acquire) &&
            InterlockedCompareExchange(&shared->present_gate_closing, 0, 0) != 0) {
            InterlockedDecrement(&shared->in_flight_blt);
            continue;
        }
        break;
    }
    const BOOL result = lvp_stretch_blt(destination, x, y, width, height, source, source_x, source_y,
                                        source_width, source_height, operation);
    InterlockedDecrement(&shared->in_flight_blt);
    return result;
}

HBITMAP WINAPI hooked_lvp_create_dib_section(HDC dc, const BITMAPINFO* info, UINT usage,
                                              VOID** bits, HANDLE section, DWORD offset) {
    drain_reclaimable_dibs();
    const HBITMAP bitmap = lvp_create_dib_section(dc, info, usage, bits, section, offset);
    if (bitmap && info && bits && *bits) {
        const auto& header = info->bmiHeader;
        const auto width = static_cast<std::int64_t>(header.biWidth);
        const auto height = static_cast<std::int64_t>(header.biHeight);
        std::uint64_t size{};
        if (width != 0 && height != 0 && header.biBitCount != 0) {
            const auto absolute_width = static_cast<std::uint64_t>(width < 0 ? -width : width);
            const auto absolute_height = static_cast<std::uint64_t>(height < 0 ? -height : height);
            const std::uint64_t row_bits = absolute_width * header.biBitCount;
            const std::uint64_t stride = ((row_bits + 31) / 32) * 4;
            if (stride <= std::numeric_limits<std::uint64_t>::max() / absolute_height)
                size = stride * absolute_height;
        }
        if (!size) size = header.biSizeImage;
        dib_ledger_add(shared, reinterpret_cast<std::uintptr_t>(bitmap),
                       reinterpret_cast<std::uintptr_t>(*bits), size, dib_kind_bitmap);
    }
    return bitmap;
}

BOOL WINAPI hooked_lvp_delete_object(HGDIOBJ object) {
    drain_reclaimable_dibs();
    if (!dib_ledger_try_delete(shared, reinterpret_cast<std::uintptr_t>(object), dib_kind_bitmap))
        return TRUE;
    return lvp_delete_object(object);
}

HDC WINAPI hooked_lvp_create_compatible_dc(HDC dc) {
    drain_reclaimable_dibs();
    const HDC created = lvp_create_compatible_dc(dc);
    if (created) dib_ledger_add(shared, reinterpret_cast<std::uintptr_t>(created), 0, 0, dib_kind_dc);
    return created;
}

BOOL WINAPI hooked_lvp_delete_dc(HDC dc) {
    drain_reclaimable_dibs();
    if (!dib_ledger_try_delete(shared, reinterpret_cast<std::uintptr_t>(dc), dib_kind_dc))
        return TRUE;
    return lvp_delete_dc(dc);
}

struct VkSurfaceFormatKHR {
    std::uint32_t format;
    std::uint32_t color_space;
};

struct VkSurfaceFormat2KHR {
    std::uint32_t s_type{1000119002u};
    void* p_next{};
    VkSurfaceFormatKHR surface_format;
};

using VkProc = void (WINAPI*)();
using IcdGetProcAddr = VkProc (WINAPI*)(void*, const char*);
IcdGetProcAddr lvp_instance_proc{}, lvp_physical_device_proc{};
std::atomic<VkProc> lvp_formats{}, lvp_formats2{};

VkSurfaceFormatKHR& format_value(VkSurfaceFormatKHR& entry) { return entry; }
VkSurfaceFormatKHR& format_value(VkSurfaceFormat2KHR& entry) { return entry.surface_format; }

template<class Query, class Surface, class Format>
std::int32_t filter_lvp_formats(Query query, void* device, Surface surface, std::uint32_t* count, Format* dst) {
    if (!is_enabled()) return query(device, surface, count, dst);

    std::uint32_t size{};
    auto result = query(device, surface, &size, nullptr);
    if (result != 0) return result;
    Format local[16]{};
    std::vector<Format> extra;
    Format* src = local;
    if (size > std::size(local)) {
        extra.resize(size);
        src = extra.data();
    }
    result = query(device, surface, &size, src);
    if (result != 0) return result;

    // Lavapipe copies rows directly into a BGRA DIB. Hide RGBA UNORM and SRGB from DXVK.
    std::uint32_t out{};
    for (std::uint32_t i = 0; i < size; ++i) {
        const auto& value = format_value(src[i]);
        if (value.format == 37 || value.format == 43) continue;
        if (dst && out < *count) format_value(dst[out]) = value;
        ++out;
    }
    if (!out) return query(device, surface, count, dst);
    if (dst && out > *count) return 5;  // VK_INCOMPLETE: *count already equals the number written.
    *count = out;
    return 0;
}

std::int32_t WINAPI hooked_lvp_formats(void* device, std::uint64_t surface, std::uint32_t* count,
                                       VkSurfaceFormatKHR* formats) {
    const auto query = std::bit_cast<decltype(&hooked_lvp_formats)>(lvp_formats.load());
    return filter_lvp_formats(query, device, surface, count, formats);
}

std::int32_t WINAPI hooked_lvp_formats2(void* device, const void* info, std::uint32_t* count,
                                        VkSurfaceFormat2KHR* formats) {
    const auto query = std::bit_cast<decltype(&hooked_lvp_formats2)>(lvp_formats2.load());
    return filter_lvp_formats(query, device, info, count, formats);
}

VkProc wrap_lvp_proc(VkProc proc, const char* name) {
    if (!proc || !is_enabled()) return proc;
    VkProc expected{};
    if (std::strcmp(name, "vkGetPhysicalDeviceSurfaceFormatsKHR") == 0) {
        lvp_formats.compare_exchange_strong(expected, proc);
        return std::bit_cast<VkProc>(&hooked_lvp_formats);
    }
    if (std::strcmp(name, "vkGetPhysicalDeviceSurfaceFormats2KHR") == 0) {
        lvp_formats2.compare_exchange_strong(expected, proc);
        return std::bit_cast<VkProc>(&hooked_lvp_formats2);
    }
    return proc;
}

VkProc WINAPI hooked_lvp_instance_proc(void* instance, const char* name) {
    return wrap_lvp_proc(lvp_instance_proc(instance, name), name);
}

VkProc WINAPI hooked_lvp_physical_device_proc(void* instance, const char* name) {
    return wrap_lvp_proc(lvp_physical_device_proc(instance, name), name);
}

void hook_vulkan_lvp(HMODULE module) {
    if (lvp_patch_started.exchange(true)) return;
    install_non_windows_hook(std::bit_cast<void*>(GetProcAddress(module, "vk_icdGetInstanceProcAddr")),
                             hooked_lvp_instance_proc, lvp_instance_proc);
    if (auto proc = GetProcAddress(module, "vk_icdGetPhysicalDeviceProcAddr"))
        install_non_windows_hook(std::bit_cast<void*>(proc), hooked_lvp_physical_device_proc, lvp_physical_device_proc);
    patch_imports(module, "gdi32.dll", {
        {"StretchBlt", hooked_lvp_stretch_blt, &lvp_stretch_blt},
        {"CreateDIBSection", hooked_lvp_create_dib_section, &lvp_create_dib_section},
        {"DeleteObject", hooked_lvp_delete_object, &lvp_delete_object},
        {"CreateCompatibleDC", hooked_lvp_create_compatible_dc, &lvp_create_compatible_dc},
        {"DeleteDC", hooked_lvp_delete_dc, &lvp_delete_dc},
    });
}

std::atomic<HMODULE> pending_user32{};
std::atomic<HMODULE> pending_winmm{};
std::atomic<HMODULE> pending_aldrv{};
std::atomic<HMODULE> pending_lvp{};
std::atomic<HMODULE> pending_d3d11{};

void install_pending_module_hooks() {
    if (HMODULE user32 = pending_user32.exchange(nullptr, std::memory_order_acq_rel))
        install_msg_wait(user32);
    if (HMODULE winmm = pending_winmm.exchange(nullptr, std::memory_order_acq_rel)) {
        install_hook(std::bit_cast<void*>(GetProcAddress(winmm, "midiOutOpen")),
                hooked_midi_out_open, midi_out_open);
    }
    if (HMODULE aldrv = pending_aldrv.exchange(nullptr, std::memory_order_acq_rel)) {
        install_hook(std::bit_cast<void*>(GetProcAddress(aldrv, "alcOpenDevice")),
                hooked_alc_open_device, alc_open_device);
    }
    if (HMODULE lvp = pending_lvp.exchange(nullptr, std::memory_order_acq_rel))
        hook_vulkan_lvp(lvp);
    if (HMODULE d3d11 = pending_d3d11.exchange(nullptr, std::memory_order_acq_rel))
        d3d11_bc7::hook_d3d11_exports(d3d11);
}

void record_audio_module(HealthFlag flag, std::wstring_view path) {
    const auto previous = InterlockedOr(&shared->health_flags, static_cast<LONG>(flag));
    if (previous & flag) return;
    const LONG diag = InterlockedCompareExchange(&shared->health_diag_flag, static_cast<LONG>(flag), 0);
    if (diag == 0 ||
        (flag == health_foreign_audio_loaded && diag == health_audioses_loaded &&
         InterlockedCompareExchange(&shared->health_diag_flag, static_cast<LONG>(flag), diag) == diag)) {
        const auto length = std::min(path.size(), std::size(shared->health_diag_module) - 1);
        std::copy_n(path.data(), length, shared->health_diag_module);
        shared->health_diag_module[length] = L'\0';
    }
}

void inspect_loaded_module(HMODULE module, PCUNICODE_STRING base_name, std::wstring_view path) {
    if (!module || !base_name) return;
    if (module_name_is(base_name, L"user32.dll")) {
        if (!msg_wait) pending_user32.store(module, std::memory_order_release);
        return;
    }
    if (module_name_is(base_name, L"winmm.dll")) {
        if (!midi_out_open) pending_winmm.store(module, std::memory_order_release);
        return;
    }
    if (path.empty()) return;
    const bool dsound = module_name_is(base_name, L"dsound.dll");
    const bool aldrv = module_name_is(base_name, L"dsoal-aldrv.dll");
    if (dsound || aldrv) {
        if (!is_windows_path(path)) {
            InterlockedExchange(&shared->dsoal_active, 1);
            if (aldrv && !alc_open_device) pending_aldrv.store(module, std::memory_order_release);
        } else if (dsound) {
            record_audio_module(health_foreign_audio_loaded, path);
        }
    } else if (module_name_is(base_name, L"audioses.dll") && is_windows_path(path)) {
        record_audio_module(health_audioses_loaded, path);
    } else if (module_name_is(base_name, L"vulkan_lvp.dll") && !is_windows_path(path)) {
        pending_lvp.store(module, std::memory_order_release);
    } else if (module_name_is(base_name, L"d3d11.dll") && !is_windows_path(path)) {
        pending_d3d11.store(module, std::memory_order_release);
    }
}

struct DllLoadedNotificationData {
    ULONG flags;
#if defined(_WIN64)
    ULONG alignment_padding;
#endif
    PCUNICODE_STRING full_name;
    PCUNICODE_STRING base_name;
    PVOID base;
    ULONG image_size;
#if defined(_WIN64)
    ULONG trailing_padding;
#endif
};

struct DllNotificationData {
    union {
        DllLoadedNotificationData loaded;
        DllLoadedNotificationData unloaded;
    };
};

using DllNotificationFunction = VOID (CALLBACK*)(ULONG, const DllNotificationData*, PVOID);
using RegisterDllNotification = NTSTATUS (NTAPI*)(ULONG, DllNotificationFunction, PVOID, PVOID*);
using UnregisterDllNotification = NTSTATUS (NTAPI*)(PVOID);
RegisterDllNotification register_dll_notification{};
UnregisterDllNotification unregister_dll_notification{};
PVOID dll_notification_cookie{};

VOID CALLBACK dll_notification(ULONG reason, const DllNotificationData* data, PVOID) {
    if (!enabled_.load() || !data) return;
    if (reason == 1) {
        invalidate_module(data->loaded.base);
        const auto* path = data->loaded.full_name;
        const std::wstring_view full_path = (path && path->Buffer)
            ? std::wstring_view{path->Buffer, path->Length / sizeof(wchar_t)}
            : std::wstring_view{};
        inspect_loaded_module(static_cast<HMODULE>(data->loaded.base), data->loaded.base_name, full_path);
    } else if (reason == 2) {
        invalidate_module(data->unloaded.base);
        if (module_name_is(data->unloaded.base_name, L"vulkan_lvp.dll")) {
            pending_lvp.store(nullptr);
            lvp_patch_started.store(false);
        }
    }
}

bool register_module_notifications() {
    if (dll_notification_cookie) return true;
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    register_dll_notification = std::bit_cast<RegisterDllNotification>(
        GetProcAddress(ntdll, "LdrRegisterDllNotification"));
    unregister_dll_notification = std::bit_cast<UnregisterDllNotification>(
        GetProcAddress(ntdll, "LdrUnregisterDllNotification"));
    return register_dll_notification &&
           register_dll_notification(0, dll_notification, nullptr, &dll_notification_cookie) >= 0;
}

void unregister_module_notifications() {
    if (dll_notification_cookie && unregister_dll_notification) {
        unregister_dll_notification(dll_notification_cookie);
        dll_notification_cookie = nullptr;
    }
}

void scan_loaded_modules() {
    DWORD required{};
    K32EnumProcessModules(GetCurrentProcess(), nullptr, 0, &required);
    std::vector<HMODULE> modules(required / sizeof(HMODULE));
    if (modules.empty() || !K32EnumProcessModules(GetCurrentProcess(), modules.data(),
                                                   static_cast<DWORD>(modules.size() * sizeof(HMODULE)),
                                                   &required)) return;
    const auto count = std::min(modules.size(), static_cast<std::size_t>(required / sizeof(HMODULE)));
    for (std::size_t i = 0; i < count; ++i) {
        wchar_t path[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(modules[i], path, MAX_PATH);
        if (!length || length >= MAX_PATH) continue;
        auto* slash = std::wcsrchr(path, L'\\');
        auto* name = slash ? slash + 1 : path;
        const auto bytes = static_cast<USHORT>(std::wcslen(name) * sizeof(wchar_t));
        UNICODE_STRING base_name{bytes, bytes, name};
        inspect_loaded_module(modules[i], &base_name, {path, length});
    }
    install_pending_module_hooks();
}

using Window = std::unique_ptr<std::remove_pointer_t<HWND>, decltype(&DestroyWindow)>;
Window dummy_window() {
    return Window(CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP, 0, 0, 64, 64,
                                  nullptr, nullptr, GetModuleHandleW(nullptr), nullptr), DestroyWindow);
}

bool hook_d3d9(HMODULE module) {
    auto wnd = dummy_window();
    if (!wnd) return false;
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = wnd.get();
    constexpr DWORD flags = D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_NOWINDOWCHANGES;
    auto create_ex = std::bit_cast<decltype(&Direct3DCreate9Ex)>(GetProcAddress(module, "Direct3DCreate9Ex"));
    ComPtr<IDirect3D9Ex> d3d_ex;
    ComPtr<IDirect3DDevice9Ex> device_ex;
    if (create_ex && SUCCEEDED(create_ex(D3D_SDK_VERSION, &d3d_ex)) &&
        SUCCEEDED(d3d_ex->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, wnd.get(), flags,
                                         &pp, nullptr, &device_ex))) {
        auto** table = *reinterpret_cast<void***>(device_ex.Get());
        const bool basic = install_non_windows_hook(table[17], hooked_present9, present9);
        install_non_windows_hook(table[121], hooked_present9ex, present9ex);
        if (basic) return true;
    }
    auto create = std::bit_cast<decltype(&Direct3DCreate9)>(GetProcAddress(module, "Direct3DCreate9"));
    ComPtr<IDirect3D9> d3d;
    if (create) d3d.Attach(create(D3D_SDK_VERSION));
    ComPtr<IDirect3DDevice9> device;
    if (!d3d || FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, wnd.get(), flags,
                                         &pp, &device))) return false;
    return install_non_windows_hook((*reinterpret_cast<void***>(device.Get()))[17], hooked_present9, present9);
}

bool hook_d3d11(HMODULE module) {
    auto create = std::bit_cast<decltype(&D3D11CreateDeviceAndSwapChain)>(
        GetProcAddress(module, "D3D11CreateDeviceAndSwapChain"));
    if (!create) return false;
    auto wnd = dummy_window();
    if (!wnd) return false;
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Width = sd.BufferDesc.Height = 64;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = wnd.get();
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    ComPtr<IDXGISwapChain> chain;
    if (FAILED(create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                      &sd, &chain, nullptr, nullptr, nullptr))) return false;
    return install_non_windows_hook((*reinterpret_cast<void***>(chain.Get()))[8], hooked_present11, present11);
}

bool hook_opengl(HMODULE module) {
    gl_finish = std::bit_cast<GlFinish>(GetProcAddress(module, "glFinish"));
    auto swap = GetProcAddress(GetModuleHandleW(L"gdi32.dll"), "SwapBuffers");
    return gl_finish && install_hook(std::bit_cast<void*>(swap), hooked_swap_buffers, swap_buffers);
}

bool try_renderer(const wchar_t* name, bool (*probe)(HMODULE)) {
    HMODULE module{};
    if (!GetModuleHandleExW(0, name, &module)) return false;
    // Keep the renderer loaded as long as its trampolines and glFinish can be called.
    // The probe owns renderer allocations. Calls through user32 still use live heaps.
    bool hooked = false;
    if (is_non_windows_module(module)) {
        const void* previous = TlsGetValue(thread_slot);
        TlsSetValue(thread_slot, &rollback_marker);
        hooked = probe(module);
        TlsSetValue(thread_slot, const_cast<void*>(previous));
    }
    if (hooked) return true;
    FreeLibrary(module);
    return false;
}

DWORD WINAPI watch_renderers(void*) {
    for (int poll = 0; poll < 300 && enabled_.load(); ++poll) {
        if (try_renderer(L"d3d9.dll", hook_d3d9) || try_renderer(L"d3d11.dll", hook_d3d11) ||
            try_renderer(L"opengl32.dll", hook_opengl)) {
            ready_.store(true);
            break;
        }
        sleep_real(100);
    }
    return 0;
}

}  // namespace

bool is_rollback_thread() noexcept {
    if (!enabled_.load(std::memory_order_acquire)) return false;
    const DWORD error = GetLastError();
    const bool rollback = !TlsGetValue(in_hook_slot) && classify_current_thread() == ThreadDomain::rollback;
    SetLastError(error);
    return rollback;
}

void maybe_park_if_requested() noexcept {
    if (!enabled_.load(std::memory_order_acquire) || !shared || !parking() || !is_rollback_thread()) return;
    checkpoint_park();
}

bool enable(SleepFn real_sleep, decltype(&GetTickCount64) real_tick, FreezeAudio freeze) noexcept {
    if (enabled_.load()) return true;
    if (!real_sleep || !real_tick || !freeze || !open_objects()) return false;
    sleep_real = real_sleep;
    tick_real = real_tick;
    freeze_audio = freeze;
    if (!list_rva) list_rva = discover_list_rva();
    if (!list_rva || !prepare_heap() || !install_system_hooks() || !install_heap_hooks()) return false;
    thread_domain_set(shared, GetCurrentThreadId(), ThreadDomain::tool);
    TlsSetValue(thread_slot, &tool_marker);
    if (shared->main_tid != 0) thread_domain_set(shared, shared->main_tid, ThreadDomain::rollback);
    ResetEvent(ev_req.get());
    ResetEvent(ev_parked.get());
    ResetEvent(ev_park_wake.get());
    InterlockedExchange(&shared->park_threads, 0);
    InterlockedExchange(&shared->park_result, 0);
    open_present_gate();
    enabled_.store(true);
    lvp_patch_started.store(false);
    if (!register_module_notifications()) {
        disable();
        return false;
    }
    scan_loaded_modules();
    if (!ready_.load()) {
        watcher.reset(CreateThread(nullptr, 0, watch_renderers, nullptr, 0, nullptr));
        if (!watcher.valid()) {
            disable();
            return false;
        }
        const DWORD tid = GetThreadId(watcher.get());
        if (tid) thread_domain_set(shared, tid, ThreadDomain::tool);
    }
    return true;
}

void disable() noexcept {
    const bool was_enabled = enabled_.exchange(false);
    unregister_module_notifications();
    if (ev_req.valid()) ResetEvent(ev_req.get());
    if (shared) {
        InterlockedExchange(&shared->park_threads, 0);
        ResetEvent(ev_park_wake.get());
        wake_all_wait_addresses();
        open_present_gate();
    }
    if (watcher.valid()) {
        WaitForSingleObject(watcher.get(), INFINITE);
        watcher.reset();
    }
    if (was_enabled) {
        AcquireSRWLockExclusive(&park_lock);
        freeze_audio(false);
        ReleaseSRWLockExclusive(&park_lock);
    }
}

void on_dll_loaded() noexcept { install_pending_module_hooks(); }

bool has_pending_audio_restore() noexcept {
    return enabled_.load(std::memory_order_acquire) && shared->pending_audio_restore != 0;
}

bool consume_pending_audio_restore(std::int64_t& qpc) noexcept {
    if (!shared || !InterlockedExchange(&shared->pending_audio_restore, 0)) return false;
    qpc = shared->pending_audio_qpc;
    return true;
}

bool is_enabled() noexcept { return enabled_.load(); }
bool is_ready() noexcept { return is_enabled() && ready_.load(); }
std::uint64_t cs_list_rva() noexcept { return list_rva; }
std::uint32_t health_flags() noexcept { return shared_get_health_flags(shared); }
std::uint64_t sys_heap_peak_bytes() noexcept { return 0; }

}  // namespace timetransle::hook::savestate
