#include <bit>
#include <cstring>

namespace {
int domain, thread, assembly, image, klass;
bool attached;
float scale = 0.5F;
float get_scale() { return scale; }
void set_scale(float value) { scale = value; }
float get_delta() { return 0.125F; }
}

extern "C" {
__declspec(dllexport) void* mono_get_root_domain() { return &domain; }
__declspec(dllexport) void* mono_thread_attach(void* d) {
    attached = d == &domain;
    return attached ? &thread : nullptr;
}
__declspec(dllexport) void mono_thread_detach(void*) { attached = false; }
__declspec(dllexport) void mono_assembly_foreach(void (*visit)(void*, void*), void* context) {
    if (attached) visit(&assembly, context);
}
__declspec(dllexport) void* mono_assembly_get_image(void* a) { return a == &assembly ? &image : nullptr; }
__declspec(dllexport) void* mono_class_from_name(void* i, const char* ns, const char* name) {
    return i == &image && !std::strcmp(ns, "UnityEngine") && !std::strcmp(name, "Time") ? &klass : nullptr;
}
__declspec(dllexport) void* mono_class_get_method_from_name(void* k, const char* name, int count) {
    if (k != &klass) return nullptr;
    if (!count && !std::strcmp(name, "get_timeScale")) return std::bit_cast<void*>(&get_scale);
    if (count == 1 && !std::strcmp(name, "set_timeScale")) return std::bit_cast<void*>(&set_scale);
    if (!count && !std::strcmp(name, "get_deltaTime")) return std::bit_cast<void*>(&get_delta);
    return nullptr;
}
__declspec(dllexport) void* mono_lookup_internal_call(void* method) { return method; }
}
