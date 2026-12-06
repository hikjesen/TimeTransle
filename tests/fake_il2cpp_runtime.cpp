#include <bit>
#include <cstring>

namespace {
float scale = 0.5F;
float get_scale() { return scale; }
void set_scale(float value) { scale = value; }
float get_delta() { return 0.125F; }
}

extern "C" __declspec(dllexport) void* il2cpp_resolve_icall(const char* name) {
    if (!std::strcmp(name, "UnityEngine.Time::get_timeScale")) return std::bit_cast<void*>(&get_scale);
    if (!std::strcmp(name, "UnityEngine.Time::set_timeScale")) return std::bit_cast<void*>(&set_scale);
    if (!std::strcmp(name, "UnityEngine.Time::get_deltaTime")) return std::bit_cast<void*>(&get_delta);
    return nullptr;
}
