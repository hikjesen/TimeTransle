#include "savestate_hooks.hpp"
#include "timetransle/shared/win_handle.hpp"

#include <MinHook.h>
#include <d3d9.h>
#include <d3d11.h>
#include <sddl.h>
#include <psapi.h>
#include <winternl.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <memory>
#include <vector>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace timetransle::hook::savestate {
namespace {

using Microsoft::WRL::ComPtr;
using SleepFn = decltype(&Sleep);
SleepFn sleep_real{};
std::atomic<bool> enabled_{}, ready_{};
std::uint64_t list_rva{};
std::uint64_t debug_slist_rva{};
UniqueHandle ev_req, ev_parked, ev_go, pinned_map, watcher;
const PinnedVaTable* pinned{};
SRWLOCK park_lock = SRWLOCK_INIT;

using AllocateHeap = PVOID (NTAPI*)(PVOID, ULONG, SIZE_T);
using ReAllocateHeap = PVOID (NTAPI*)(PVOID, ULONG, PVOID, SIZE_T);
using FreeHeap = BOOLEAN (NTAPI*)(PVOID, ULONG, PVOID);
using SizeHeap = SIZE_T (NTAPI*)(PVOID, ULONG, PVOID);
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

HANDLE g_sys_heap{}, g_process_heap{};
std::uintptr_t heap_base{}, heap_size{}, self_base{}, self_end{};
DWORD thread_slot = TLS_OUT_OF_INDEXES;
char private_heap_marker, process_heap_marker;
// MemoryMappedFilenameInformation returns a counted string followed by its text.
struct MappedName {
    UNICODE_STRING name;
    wchar_t buffer[1024];
};
MappedName windows_path{};

bool prepare_heap() {
    if (g_sys_heap) return true;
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
    constexpr SIZE_T maximum = sizeof(void*) == 8 ? 64 * 1024 * 1024 : 16 * 1024 * 1024;
    HANDLE heap = HeapCreate(0, initial, maximum);
    if (!heap) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(heap, &mbi, sizeof(mbi)) && mbi.Type == MEM_PRIVATE) {
        const auto base = reinterpret_cast<std::uintptr_t>(mbi.AllocationBase);
        auto cursor = base;
        while (VirtualQuery(reinterpret_cast<void*>(cursor), &mbi, sizeof(mbi)) &&
               reinterpret_cast<std::uintptr_t>(mbi.AllocationBase) == base) {
            cursor += mbi.RegionSize;
        }
        if (cursor - base >= maximum) {
            const DWORD slot = TlsAlloc();
            if (slot < TLS_MINIMUM_AVAILABLE) {
                thread_slot = slot;
                heap_base = base;
                heap_size = cursor - base;
                g_process_heap = GetProcessHeap();
                g_sys_heap = heap;
                return true;
            }
            if (slot != TLS_OUT_OF_INDEXES) TlsFree(slot);
        }
    }
    HeapDestroy(heap);
    return false;
}

bool private_heap_start_address() {
    void* start{};
    if (query_thread(GetCurrentThread(), 9, &start, sizeof(start), nullptr) < 0 || !start) return false;
    const auto addr = reinterpret_cast<std::uintptr_t>(start);
    if (addr >= self_base && addr < self_end) return true;
    MappedName mapped;
    if (query_memory(GetCurrentProcess(), start, 2, &mapped, sizeof(mapped), nullptr) < 0 ||
        !prefix_matches(&windows_path.name, &mapped.name, TRUE)) return false;

    // DirectSound workers create pools whose slabs are allocated on game threads.
    // Keep both on ProcessHeap so load restores the free-list head with its nodes.
    constexpr wchar_t dsound[] = L"\\dsound.dll";
    constexpr int suffix_length = ARRAYSIZE(dsound) - 1;
    const int length = mapped.name.Length / sizeof(wchar_t);
    return length < suffix_length ||
           CompareStringOrdinal(mapped.name.Buffer + length - suffix_length, suffix_length,
                                dsound, suffix_length, TRUE) != CSTR_EQUAL;
}

bool uses_private_heap() {
    const DWORD error = GetLastError();
    // Addresses of static markers avoid DLL TLS initialization and expansion-slot allocation.
    void* owner = TlsGetValue(thread_slot);
    if (!owner) {
        owner = private_heap_start_address() ? &private_heap_marker : &process_heap_marker;
        TlsSetValue(thread_slot, owner);
    }
    SetLastError(error);
    return owner == &private_heap_marker;
}

bool is_private_block(void* heap, const void* ptr) {
    return g_sys_heap && heap == g_process_heap && ptr &&
           reinterpret_cast<std::uintptr_t>(ptr) - heap_base < heap_size;
}

PVOID NTAPI hooked_alloc_heap(PVOID heap, ULONG flags, SIZE_T size) {
    if (enabled_.load(std::memory_order_relaxed) && heap == g_process_heap && uses_private_heap()) {
        if (auto ptr = alloc_heap(g_sys_heap, flags & ~(HEAP_NO_SERIALIZE | HEAP_GENERATE_EXCEPTIONS), size))
            return ptr;
    }
    return alloc_heap(heap, flags, size);
}

BOOLEAN NTAPI hooked_free_heap(PVOID heap, ULONG flags, PVOID ptr) {
    if (is_private_block(heap, ptr)) return free_heap(g_sys_heap, flags & ~HEAP_NO_SERIALIZE, ptr);
    return free_heap(heap, flags, ptr);
}

SIZE_T NTAPI hooked_size_heap(PVOID heap, ULONG flags, PVOID ptr) {
    if (is_private_block(heap, ptr)) return size_heap(g_sys_heap, flags & ~HEAP_NO_SERIALIZE, ptr);
    return size_heap(heap, flags, ptr);
}

BOOLEAN NTAPI hooked_get_user_info_heap(PVOID heap, ULONG flags, PVOID ptr, PVOID* value, PULONG user_flags) {
    if (is_private_block(heap, ptr)) return get_user_info_heap(g_sys_heap, flags & ~HEAP_NO_SERIALIZE, ptr, value, user_flags);
    return get_user_info_heap(heap, flags, ptr, value, user_flags);
}

BOOLEAN NTAPI hooked_set_user_value_heap(PVOID heap, ULONG flags, PVOID ptr, PVOID value) {
    if (is_private_block(heap, ptr)) return set_user_value_heap(g_sys_heap, flags & ~HEAP_NO_SERIALIZE, ptr, value);
    return set_user_value_heap(heap, flags, ptr, value);
}

BOOLEAN NTAPI hooked_set_user_flags_heap(PVOID heap, ULONG flags, PVOID ptr, ULONG reset, ULONG set) {
    if (is_private_block(heap, ptr)) return set_user_flags_heap(g_sys_heap, flags & ~HEAP_NO_SERIALIZE, ptr, reset, set);
    return set_user_flags_heap(heap, flags, ptr, reset, set);
}

BOOLEAN NTAPI hooked_validate_heap(PVOID heap, ULONG flags, LPCVOID ptr) {
    if (is_private_block(heap, ptr)) return validate_heap(g_sys_heap, flags & ~HEAP_NO_SERIALIZE, ptr);
    return validate_heap(heap, flags, ptr);
}

PVOID NTAPI hooked_realloc_heap(PVOID heap, ULONG flags, PVOID ptr, SIZE_T size) {
    if (!is_private_block(heap, ptr)) {
        if (heap != g_process_heap || !uses_private_heap()) return realloc_heap(heap, flags, ptr, size);
        // RtlpReAllocateHeap calls RtlAllocateHeap for a move, then decodes the
        // replacement block with the original heap's encoding and lock held.
        TlsSetValue(thread_slot, &process_heap_marker);
        __try {
            return realloc_heap(heap, flags, ptr, size);
        } __finally {
            const DWORD error = GetLastError();
            TlsSetValue(thread_slot, &private_heap_marker);
            SetLastError(error);
        }
    }
    const ULONG serialized = flags & ~HEAP_NO_SERIALIZE;
    if (flags & HEAP_REALLOC_IN_PLACE_ONLY) return realloc_heap(g_sys_heap, serialized, ptr, size);
    if (auto next = realloc_heap(g_sys_heap, serialized & ~HEAP_GENERATE_EXCEPTIONS, ptr, size)) return next;
    const auto old_size = size_heap(g_sys_heap, 0, ptr);
    if (old_size == static_cast<SIZE_T>(-1)) return nullptr;
    PVOID user_value{};
    ULONG user_flags{};
    if (!get_user_info_heap(g_sys_heap, 0, ptr, &user_value, &user_flags)) return nullptr;
    // A reserved but empty user-value slot also needs to remain writable after migration.
    constexpr ULONG settable_user_value = 0x100; // HEAP_SETTABLE_USER_VALUE
    auto next = alloc_heap(heap, flags | user_flags | settable_user_value, size);
    if (!next) return nullptr;
    if (user_value && !set_user_value_heap(heap, flags & HEAP_NO_SERIALIZE, next, user_value)) {
        free_heap(heap, flags & HEAP_NO_SERIALIZE, next);
        return nullptr;
    }
    std::memcpy(next, ptr, std::min(old_size, size));
    free_heap(g_sys_heap, 0, ptr);
    return next;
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
    return queue("RtlAllocateHeap", hooked_alloc_heap, alloc_heap) &&
           queue("RtlReAllocateHeap", hooked_realloc_heap, realloc_heap) &&
           queue("RtlFreeHeap", hooked_free_heap, free_heap) &&
           queue("RtlSizeHeap", hooked_size_heap, size_heap) &&
           queue("RtlGetUserInfoHeap", hooked_get_user_info_heap, get_user_info_heap) &&
           queue("RtlSetUserValueHeap", hooked_set_user_value_heap, set_user_value_heap) &&
           queue("RtlSetUserFlagsHeap", hooked_set_user_flags_heap, set_user_flags_heap) &&
           queue("RtlValidateHeap", hooked_validate_heap, validate_heap) && MH_ApplyQueued() == MH_OK;
}

bool open_objects() {
    if (pinned) return true;
    const auto pid = GetCurrentProcessId();
    PSECURITY_DESCRIPTOR descriptor{};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;AU)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &descriptor, nullptr)) return false;
    SECURITY_ATTRIBUTES sa{sizeof(sa), descriptor, FALSE};
    ev_req.reset(CreateEventW(&sa, TRUE, FALSE, barrier_req_name(pid).c_str()));
    ev_parked.reset(CreateEventW(&sa, FALSE, FALSE, barrier_parked_name(pid).c_str()));
    ev_go.reset(CreateEventW(&sa, TRUE, FALSE, barrier_go_name(pid).c_str()));
    pinned_map.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0,
                                        sizeof(PinnedVaTable), pinned_va_name(pid).c_str()));
    LocalFree(descriptor);
    if (!ev_req.valid() || !ev_parked.valid() || !ev_go.valid() || !pinned_map.valid()) return false;
    // Detours can still be returning at disable. Keep their view and handles for process lifetime.
    pinned = static_cast<const PinnedVaTable*>(
        MapViewOfFile(pinned_map.get(), FILE_MAP_READ, 0, 0, sizeof(PinnedVaTable)));
    return pinned != nullptr;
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

std::uint64_t discover_debug_slist_rva() {
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto first = std::bit_cast<decltype(&RtlFirstEntrySList)>(GetProcAddress(ntdll, "RtlFirstEntrySList"));
    if (!first) return 0;
    const auto base = reinterpret_cast<std::uintptr_t>(ntdll);
    std::vector<PSLIST_HEADER> candidates;
    for (int attempt = 0; attempt < 3; ++attempt) {
        CRITICAL_SECTION cs1, cs2;
        InitializeCriticalSection(&cs1);
        InitializeCriticalSection(&cs2);
        const auto dbg1 = reinterpret_cast<PSLIST_ENTRY>(contend_for_debug_info(cs1));
        const auto dbg2 = reinterpret_cast<PSLIST_ENTRY>(contend_for_debug_info(cs2));
        DeleteCriticalSection(&cs1);
        candidates.clear();
        if (dbg1 && dbg2) {
            MEMORY_BASIC_INFORMATION mbi{};
            for (auto addr = base; VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) &&
                 mbi.AllocationBase == ntdll; addr += mbi.RegionSize) {
                if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD) ||
                    !(mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY))) continue;
                for (auto p = addr; p + sizeof(SLIST_HEADER) <= addr + mbi.RegionSize; p += alignof(SLIST_HEADER)) {
                    const auto head = reinterpret_cast<PSLIST_HEADER>(p);
                    if (first(head) == dbg1) candidates.push_back(head);
                }
            }
        }
        DeleteCriticalSection(&cs2);
        for (const auto head : candidates) {
            PSLIST_ENTRY next{};
            // Another thread can pop and release dbg2 between the two observations.
            if (first(head) == dbg2 && ReadProcessMemory(GetCurrentProcess(), dbg2, &next, sizeof(next), nullptr) &&
                next == dbg1) return reinterpret_cast<std::uintptr_t>(head) - base;
        }
    }
    return 0;
}

template<class Fn>
bool install(void* target, Fn detour, Fn& original) {
    if (original) return true;
    if (!target || MH_CreateHook(target, std::bit_cast<void*>(detour),
                                 reinterpret_cast<void**>(&original)) != MH_OK) return false;
    if (MH_EnableHook(target) == MH_OK) return true;
    MH_RemoveHook(target);
    original = nullptr;
    return false;
}

using FreeMemory = LONG (NTAPI*)(HANDLE, PVOID*, PSIZE_T, ULONG);
FreeMemory free_memory{};
std::atomic<std::uintptr_t> deferred_releases[4096]{};
std::atomic<std::size_t> deferred_high_water{};
decltype(&SleepConditionVariableSRW) sleep_srw{};
decltype(&SleepConditionVariableCS) sleep_cs{};

bool is_pinned_va(void* base) {
    const LONG count = pinned->count;
    return count > 0 && count <= static_cast<LONG>(pinned_va_capacity) &&
           std::binary_search(pinned->bases, pinned->bases + count, reinterpret_cast<std::uintptr_t>(base));
}

void record_deferred_release(std::uintptr_t address) {
    const auto limit = deferred_high_water.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < limit; ++i) {
        if (deferred_releases[i].load(std::memory_order_relaxed) == address) return;
    }
    for (std::size_t i = 0; i < std::size(deferred_releases); ++i) {
        std::uintptr_t expected = 0;
        if (deferred_releases[i].compare_exchange_strong(expected, address, std::memory_order_acq_rel)) {
            auto cur = deferred_high_water.load(std::memory_order_relaxed);
            while (i + 1 > cur &&
                   !deferred_high_water.compare_exchange_weak(cur, i + 1, std::memory_order_release)) {}
            return;
        }
        if (expected == address) return;
    }
}

LONG NTAPI hooked_free(HANDLE proc, PVOID* base, PSIZE_T size, ULONG type) {
    if (enabled_.load() && proc == GetCurrentProcess() && (type & MEM_RELEASE) &&
        base && *base && is_pinned_va(*base)) {
        const auto address = reinterpret_cast<std::uintptr_t>(*base);
        SIZE_T zero{};
        const LONG status = free_memory(proc, base, size ? size : &zero, MEM_DECOMMIT);
        if (status >= 0) record_deferred_release(address);
        return status;
    }
    return free_memory(proc, base, size, type);
}

void drain_deferred_releases() {
    const auto limit = deferred_high_water.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < limit; ++i) {
        std::uintptr_t address = deferred_releases[i].load(std::memory_order_acquire);
        if (!address) continue;
        void* base = reinterpret_cast<void*>(address);
        if (is_pinned_va(base)) continue;
        if (!deferred_releases[i].compare_exchange_strong(address, 0, std::memory_order_acq_rel)) continue;
        MEMORY_BASIC_INFORMATION mbi{};
        bool reserved = false;
        for (auto cur = address; VirtualQuery(reinterpret_cast<void*>(cur), &mbi, sizeof(mbi)) &&
                                 mbi.AllocationBase == base;) {
            reserved = mbi.Type == MEM_PRIVATE && mbi.State == MEM_RESERVE;
            if (!reserved) break;
            const auto next = cur + mbi.RegionSize;
            if (next <= cur) break;
            cur = next;
        }
        if (reserved) {
            SIZE_T zero{};
            free_memory(GetCurrentProcess(), &base, &zero, MEM_RELEASE);
        }
    }
}

BOOL WINAPI hooked_sleep_srw(PCONDITION_VARIABLE cv, PSRWLOCK lock, DWORD ms, ULONG flags) {
    if (!enabled_.load() || ms != INFINITE) return sleep_srw(cv, lock, ms, flags);
    const BOOL ok = sleep_srw(cv, lock, 16, flags);
    return ok || GetLastError() == ERROR_TIMEOUT;
}

BOOL WINAPI hooked_sleep_cs(PCONDITION_VARIABLE cv, PCRITICAL_SECTION lock, DWORD ms) {
    if (!enabled_.load() || ms != INFINITE) return sleep_cs(cv, lock, ms);
    const BOOL ok = sleep_cs(cv, lock, 16);
    return ok || GetLastError() == ERROR_TIMEOUT;
}

bool install_system_hooks() {
    const auto cv_proc = [](const char* name) {
        auto fn = GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), name);
        if (!fn) fn = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name);
        return std::bit_cast<void*>(fn);
    };
    auto free_fn = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtFreeVirtualMemory");
    return install(std::bit_cast<void*>(free_fn), hooked_free, free_memory) &&
           install(cv_proc("SleepConditionVariableSRW"), hooked_sleep_srw, sleep_srw) &&
           install(cv_proc("SleepConditionVariableCS"), hooked_sleep_cs, sleep_cs);
}

bool park_requested() {
    return WaitForSingleObject(ev_req.get(), 0) == WAIT_OBJECT_0;
}

template<class Drain>
void park_at_clean_boundary(Drain&& drain) {
    if (!TryAcquireSRWLockExclusive(&park_lock)) return;
    if (enabled_.load() && park_requested()) {
        if (!drain()) sleep_real(20);
        SetEvent(ev_parked.get());
        WaitForSingleObject(ev_go.get(), 20000);
        drain_deferred_releases();
    }
    ReleaseSRWLockExclusive(&park_lock);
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

bool is_non_windows_module(HMODULE module) {
    wchar_t path[MAX_PATH]{}, windows[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    const UINT prefix = GetWindowsDirectoryW(windows, MAX_PATH);
    if (!length || length >= MAX_PATH || !prefix || prefix >= MAX_PATH) return false;
    return length < prefix || _wcsnicmp(path, windows, prefix) != 0 ||
           (path[prefix] != L'\\' && path[prefix] != L'\0' && windows[prefix - 1] != L'\\');
}

template<class Fn>
bool install_present(void* target, Fn detour, Fn& original) {
    HMODULE owner{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                            reinterpret_cast<LPCWSTR>(target), &owner)) return false;
    if (is_non_windows_module(owner) && install(target, detour, original)) return true;
    FreeLibrary(owner);
    return false;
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
        const bool basic = install_present(table[17], hooked_present9, present9);
        const bool extended = install_present(table[121], hooked_present9ex, present9ex);
        return basic || extended;
    }
    auto create = std::bit_cast<decltype(&Direct3DCreate9)>(GetProcAddress(module, "Direct3DCreate9"));
    ComPtr<IDirect3D9> d3d;
    if (create) d3d.Attach(create(D3D_SDK_VERSION));
    ComPtr<IDirect3DDevice9> device;
    if (!d3d || FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, wnd.get(), flags,
                                         &pp, &device))) return false;
    return install_present((*reinterpret_cast<void***>(device.Get()))[17], hooked_present9, present9);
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
    return install_present((*reinterpret_cast<void***>(chain.Get()))[8], hooked_present11, present11);
}

bool hook_opengl(HMODULE module) {
    gl_finish = std::bit_cast<GlFinish>(GetProcAddress(module, "glFinish"));
    auto swap = GetProcAddress(GetModuleHandleW(L"gdi32.dll"), "SwapBuffers");
    return gl_finish && install(std::bit_cast<void*>(swap), hooked_swap_buffers, swap_buffers);
}

bool try_renderer(const wchar_t* name, bool (*probe)(HMODULE)) {
    HMODULE module{};
    if (!GetModuleHandleExW(0, name, &module)) return false;
    // Keep the renderer loaded as long as its trampolines and glFinish can be called.
    if (is_non_windows_module(module) && probe(module)) return true;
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

bool enable(SleepFn real_sleep) noexcept {
    if (enabled_.load()) return true;
    if (!real_sleep || !open_objects()) return false;
    sleep_real = real_sleep;
    if (!list_rva) list_rva = discover_list_rva();
    if (!debug_slist_rva) debug_slist_rva = discover_debug_slist_rva();
    if (!list_rva || !debug_slist_rva || !prepare_heap() || !install_system_hooks() || !install_heap_hooks()) return false;
    ResetEvent(ev_req.get());
    ResetEvent(ev_parked.get());
    ResetEvent(ev_go.get());
    enabled_.store(true);
    if (!ready_.load()) {
        watcher.reset(CreateThread(nullptr, 0, watch_renderers, nullptr, 0, nullptr));
        if (!watcher.valid()) {
            disable();
            return false;
        }
    }
    return true;
}

void disable() noexcept {
    if (!enabled_.exchange(false)) return;
    ResetEvent(ev_req.get());
    SetEvent(ev_go.get());
    if (watcher.valid()) {
        WaitForSingleObject(watcher.get(), INFINITE);
        watcher.reset();
    }
    // Drain a previous park before a new enable can reset the manual-reset Go event.
    AcquireSRWLockExclusive(&park_lock);
    drain_deferred_releases();
    ReleaseSRWLockExclusive(&park_lock);
}

bool is_enabled() noexcept { return enabled_.load(); }
bool is_ready() noexcept { return is_enabled() && ready_.load(); }
std::uint64_t cs_list_rva() noexcept { return list_rva; }
std::uint64_t cs_debug_slist_rva() noexcept { return debug_slist_rva; }
std::uint64_t sys_heap_base() noexcept { return heap_base; }
std::uint64_t sys_heap_size() noexcept { return heap_size; }

}  // namespace timetransle::hook::savestate
