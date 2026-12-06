#pragma once
#include "settings_store.hpp"
#include <bitset>

namespace timetransle::controller {
inline constexpr UINT shortcut_action_message = WM_APP + 1;
inline constexpr UINT shortcut_recorded_message = WM_APP + 2;

class ShortcutManager {
public:
    bool install(HWND window, const ShortcutBindings& bindings);
    ~ShortcutManager();
    void set_bindings(const ShortcutBindings& bindings) { bindings_ = bindings; }
    void set_recording(bool recording) { recording_ = recording; }
    static std::optional<ShortcutCombo> recorded_combo(WPARAM mask, LPARAM key);
private:
    static LRESULT CALLBACK hook_proc(int code, WPARAM message, LPARAM data);
    bool handle_key(DWORD key, bool up);
    HWND window_{};
    HHOOK hook_{};
    ShortcutBindings bindings_;
    std::bitset<256> active_;
    bool recording_{};
};
} // namespace timetransle::controller
