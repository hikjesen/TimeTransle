#include "timetransle/hook/unity_adapter.hpp"
#include "timetransle/shared/win_handle.hpp"

#include <TlHelp32.h>

#include <bit>
#include <cmath>
#include <cstddef>
#include <limits>

namespace timetransle::hook {
namespace {

struct MonoDomain;
struct MonoThread;
struct MonoAssembly;
struct MonoImage;
struct MonoClass;
struct MonoMethod;

using MonoGetRootDomain = MonoDomain*(__cdecl*)();
using MonoThreadAttach = MonoThread*(__cdecl*)(MonoDomain* domain);
using MonoThreadDetach = void(__cdecl*)(MonoThread* thread);
using MonoAssemblyForeachCallback = void(__cdecl*)(MonoAssembly* assembly, void* data);
using MonoAssemblyForeach = void(__cdecl*)(MonoAssemblyForeachCallback callback, void* data);
using MonoAssemblyGetImage = MonoImage*(__cdecl*)(MonoAssembly* assembly);
using MonoClassFromName = MonoClass*(__cdecl*)(
    MonoImage* image,
    const char* name_space,
    const char* name);
using MonoClassGetMethodFromName = MonoMethod*(__cdecl*)(
    MonoClass* klass,
    const char* name,
    int parameter_count);
using MonoLookupInternalCall = void*(__cdecl*)(MonoMethod* method);

struct MonoApi {
    MonoGetRootDomain get_root_domain{};
    MonoThreadAttach thread_attach{};
    MonoThreadDetach thread_detach{};
    MonoAssemblyForeach assembly_foreach{};
    MonoAssemblyGetImage assembly_get_image{};
    MonoClassFromName class_from_name{};
    MonoClassGetMethodFromName class_get_method_from_name{};
    MonoLookupInternalCall lookup_internal_call{};
};

template <typename Function>
[[nodiscard]] Function resolve(const HMODULE module, const char* const name) noexcept {
    return std::bit_cast<Function>(GetProcAddress(module, name));
}

[[nodiscard]] bool resolve_mono_api(const HMODULE module, MonoApi& output) noexcept {
    output = {
        .get_root_domain = resolve<MonoGetRootDomain>(module, "mono_get_root_domain"),
        .thread_attach = resolve<MonoThreadAttach>(module, "mono_thread_attach"),
        .thread_detach = resolve<MonoThreadDetach>(module, "mono_thread_detach"),
        .assembly_foreach = resolve<MonoAssemblyForeach>(module, "mono_assembly_foreach"),
        .assembly_get_image = resolve<MonoAssemblyGetImage>(module, "mono_assembly_get_image"),
        .class_from_name = resolve<MonoClassFromName>(module, "mono_class_from_name"),
        .class_get_method_from_name = resolve<MonoClassGetMethodFromName>(
            module,
            "mono_class_get_method_from_name"),
        .lookup_internal_call = resolve<MonoLookupInternalCall>(
            module,
            "mono_lookup_internal_call"),
    };
    return output.get_root_domain != nullptr && output.thread_attach != nullptr &&
           output.thread_detach != nullptr &&
           output.assembly_foreach != nullptr && output.assembly_get_image != nullptr &&
           output.class_from_name != nullptr &&
           output.class_get_method_from_name != nullptr &&
           output.lookup_internal_call != nullptr;
}

struct AssemblySearchContext {
    const MonoApi* api{};
    UnityDiscovery* result{};
};

void __cdecl inspect_assembly(MonoAssembly* const assembly, void* const raw_context) {
    auto& context = *static_cast<AssemblySearchContext*>(raw_context);
    if (context.result->complete() || assembly == nullptr) {
        return;
    }

    auto* const image = context.api->assembly_get_image(assembly);
    auto* const klass = image == nullptr
                            ? nullptr
                            : context.api->class_from_name(image, "UnityEngine", "Time");
    if (klass == nullptr) {
        return;
    }

    auto* const get_time_scale =
        context.api->class_get_method_from_name(klass, "get_timeScale", 0);
    auto* const set_time_scale =
        context.api->class_get_method_from_name(klass, "set_timeScale", 1);
    auto* const get_delta_time =
        context.api->class_get_method_from_name(klass, "get_deltaTime", 0);
    if (get_time_scale == nullptr || set_time_scale == nullptr ||
        get_delta_time == nullptr) {
        return;
    }

    const auto get_target = context.api->lookup_internal_call(get_time_scale);
    const auto set_target = context.api->lookup_internal_call(set_time_scale);
    const auto delta_target = context.api->lookup_internal_call(get_delta_time);
    if (get_target == nullptr || set_target == nullptr || delta_target == nullptr ||
        get_target == set_target || get_target == delta_target ||
        set_target == delta_target) {
        return;
    }

    context.result->get_time_scale = get_target;
    context.result->set_time_scale = set_target;
    context.result->get_delta_time = delta_target;
}

}  // namespace

UnityDiscovery discover_unity_runtime() noexcept {
    UnityDiscovery result;
    UniqueHandle modules(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId()));
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!modules.valid() || !Module32FirstW(modules.get(), &entry)) return result;

    using ResolveIcall = void*(__cdecl*)(const char*);
    do {
        const auto icall = resolve<ResolveIcall>(entry.hModule, "il2cpp_resolve_icall");
        if (icall) {
            result = {TargetRuntime::unity_il2cpp,
                      icall("UnityEngine.Time::get_timeScale"),
                      icall("UnityEngine.Time::set_timeScale"),
                      icall("UnityEngine.Time::get_deltaTime")};
            if (result.complete()) return result;
        }
    } while (Module32NextW(modules.get(), &entry));

    MonoApi api;
    if (!Module32FirstW(modules.get(), &entry)) return result;
    do {
        if (resolve_mono_api(entry.hModule, api)) {
            result = {TargetRuntime::unity_mono};
            break;
        }
    } while (Module32NextW(modules.get(), &entry));
    if (result.runtime != TargetRuntime::unity_mono) return result;
    auto* const domain = api.get_root_domain();
    if (domain == nullptr) {
        return result;
    }

    // Initialization runs on an injector-created native thread. It is not yet
    // registered with Mono, and mono_thread_current is not safe to call from
    // that state on Unity's cooperative runtime. Attach first, before invoking
    // any API that requires Mono thread state.
    auto* const attached_thread = api.thread_attach(domain);
    if (attached_thread == nullptr) {
        return result;
    }

    AssemblySearchContext search{.api = &api, .result = &result};
    api.assembly_foreach(&inspect_assembly, &search);
    api.thread_detach(attached_thread);
    return result;
}

bool UnityAdapter::activate(TargetRuntime runtime, UnityTimeGetter get_ts, UnityTimeSetter set_ts,
                            UnityTimeGetter get_dt, std::uint64_t initial_revision) noexcept {
    if (!get_ts || !set_ts || !get_dt) return false;
    std::lock_guard lock(mutex_);
    runtime_ = runtime;
    get_ts_ = get_ts;
    set_ts_ = set_ts;
    get_dt_ = get_dt;
    desired_revision_ = applied_revision_ = initial_revision;
    effect_ = EffectState::applied;
    active_.store(true);
    return true;
}

void UnityAdapter::mark_degraded(TargetRuntime runtime) noexcept {
    std::lock_guard lock(mutex_);
    runtime_ = runtime;
    effect_ = EffectState::degraded;
    active_.store(false);
}

void UnityAdapter::fill_status(StatusPacket& packet) noexcept {
    std::lock_guard lock(mutex_);
    packet.runtime = runtime_;
    packet.effect = effect_;
}

void UnityAdapter::queue_state(double multiplier, bool paused, std::uint64_t revision) noexcept {
    std::lock_guard lock(mutex_);
    if (!is_active()) return;
    multiplier_ = multiplier;
    desired_paused_ = paused;
    desired_revision_ = revision;
    if (!paused) {
        pending_step_frames_ = 0;
        stepping_active_ = false;
    }
    effect_ = EffectState::pending;
}

void UnityAdapter::request_step(std::uint64_t revision) noexcept {
    std::lock_guard lock(mutex_);
    if (!is_active() || !desired_paused_) return;
    ++pending_step_frames_;
    desired_revision_ = revision;
    effect_ = EffectState::pending;
}

void UnityAdapter::reset_to_normal(std::uint64_t revision) noexcept {
    queue_state(initial_speed, false, revision);
}

float UnityAdapter::get_time_scale() noexcept {
    std::lock_guard lock(mutex_);
    return scale_known_ ? game_scale_ : get_ts_();
}

void UnityAdapter::apply_scale() noexcept {
    if (!scale_known_) {
        game_scale_ = get_ts_();
        scale_known_ = true;
    }
    const double scale = desired_paused_ ? (stepping_active_ ? game_scale_ : 0.0)
                                         : game_scale_ * multiplier_;
    if (!std::isfinite(scale) || scale > std::numeric_limits<float>::max()) {
        set_ts_(game_scale_);
        effect_ = EffectState::failed;
    } else {
        set_ts_(static_cast<float>(scale));
        effect_ = pending_step_frames_ ? EffectState::pending : EffectState::applied;
    }
    applied_revision_ = desired_revision_;
}

void UnityAdapter::set_time_scale(float value) noexcept {
    std::lock_guard lock(mutex_);
    game_scale_ = value;
    scale_known_ = true;
    apply_scale();
}

float UnityAdapter::get_delta_time() noexcept {
    const float dt = get_dt_();
    std::lock_guard lock(mutex_);
    if (stepping_active_) {
        if (dt > 0.0F || !desired_paused_ || (scale_known_ && game_scale_ <= 0.0F)) {
            stepping_active_ = false;
            apply_scale();
        }
    } else if (desired_paused_ && pending_step_frames_ &&
               (dt <= 0.0F || (scale_known_ && game_scale_ <= 0.0F))) {
        --pending_step_frames_;
        stepping_active_ = true;
        apply_scale();
    } else if (applied_revision_ != desired_revision_) {
        apply_scale();
    }
    return dt;
}

}  // namespace timetransle::hook
