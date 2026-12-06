#include "check.hpp"
#include "timetransle/hook/unity_adapter.hpp"

#include <bit>

using namespace timetransle;
using namespace timetransle::hook;

namespace {
float dt;
float frame_delta() { return dt; }
}

int wmain(int argc, wchar_t** argv) {
    CHECK(argc == 3);
    for (int i = 1; i <= 2; ++i) {
        const auto module = LoadLibraryW(argv[i]);
        CHECK(module);
        const auto found = discover_unity_runtime();
        CHECK(found.runtime == (i == 1 ? TargetRuntime::unity_il2cpp : TargetRuntime::unity_mono));
        CHECK(found.complete());
        const auto get = std::bit_cast<UnityTimeGetter>(found.get_time_scale);
        const auto set = std::bit_cast<UnityTimeSetter>(found.set_time_scale);
        CHECK(std::bit_cast<UnityTimeGetter>(found.get_delta_time)() == 0.125F);

        UnityAdapter adapter;
        CHECK(adapter.activate(found.runtime, get, set, frame_delta, 0));
        adapter.queue_state(4.0, false, 1);
        dt = 0;
        adapter.get_delta_time();
        CHECK(adapter.get_time_scale() == 0.5F && get() == 2.0F);
        adapter.set_time_scale(0.25F);
        CHECK(adapter.get_time_scale() == 0.25F && get() == 1.0F);
        adapter.queue_state(4.0, true, 2);
        adapter.get_delta_time();
        CHECK(get() == 0);
        adapter.request_step(3);
        for (int call = 0; call < 3; ++call) {
            CHECK(adapter.get_delta_time() == 0 && get() == 0.25F);
        }
        dt = 0.016F;
        CHECK(adapter.get_delta_time() == dt && get() == 0);
        dt = 0;
        CHECK(adapter.get_delta_time() == 0 && get() == 0);
        adapter.reset_to_normal(4);
        adapter.get_delta_time();
        CHECK(get() == 0.25F && adapter.get_time_scale() == 0.25F);
        CHECK(FreeLibrary(module));
    }
}
