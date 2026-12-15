#include "savestate_hooks.hpp"

BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID) {
    if (reason == DLL_THREAD_DETACH) timetransle::hook::savestate::on_thread_detach();
    return TRUE;
}
