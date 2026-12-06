#include "shortcut_manager.hpp"
#include <algorithm>

namespace timetransle::controller {
namespace {
ShortcutManager* owner{};
}

bool ShortcutManager::install(HWND window, const ShortcutBindings& bindings) {
    window_ = window;
    bindings_ = bindings;
    hook_ = SetWindowsHookExW(WH_KEYBOARD_LL, hook_proc, GetModuleHandleW(nullptr), 0);
    if (hook_) owner = this;
    return hook_ != nullptr;
}

ShortcutManager::~ShortcutManager() {
    if (hook_) UnhookWindowsHookEx(hook_);
    if (owner == this) owner = nullptr;
}

LRESULT CALLBACK ShortcutManager::hook_proc(int code, WPARAM message, LPARAM data) {
    if (code == HC_ACTION && owner) {
        const auto key = reinterpret_cast<const KBDLLHOOKSTRUCT*>(data)->vkCode;
        if (owner->handle_key(key, message == WM_KEYUP || message == WM_SYSKEYUP)) return 1;
    }
    return CallNextHookEx(nullptr, code, message, data);
}

bool ShortcutManager::handle_key(DWORD key, bool up) {
    if (key >= active_.size()) return false;
    if (active_[key]) {
        if (up) active_.reset(key);
        return true;
    }
    if (up || (key >= VK_LSHIFT && key <= VK_RMENU) || key == VK_LWIN || key == VK_RWIN ||
        std::find(modifier_keys.begin(), modifier_keys.end(), key) != modifier_keys.end()) return false;

    unsigned mask{};
    for (size_t i = 0; i < modifier_keys.size(); ++i)
        if (GetAsyncKeyState(static_cast<int>(modifier_keys[i])) & 0x8000) mask |= 1U << i;
    if (recording_) {
        recording_ = false;
        PostMessageW(window_, shortcut_recorded_message, mask, key == VK_ESCAPE && !mask ? 0 : key);
    } else {
        size_t action{};
        for (; action < std::size(binding_fields); ++action) {
            const auto& combo = bindings_.*binding_fields[action].member;
            if (!combo || combo->key != key) continue;
            unsigned required{};
            for (size_t i = 0; i < modifier_keys.size(); ++i)
                if (std::find(combo->modifiers.begin(), combo->modifiers.end(), modifier_keys[i]) !=
                    combo->modifiers.end()) required |= 1U << i;
            if (required == mask) break;
        }
        if (action == std::size(binding_fields)) return false;
        PostMessageW(window_, shortcut_action_message, action, 0);
    }
    active_.set(key);
    return true;
}

std::optional<ShortcutCombo> ShortcutManager::recorded_combo(WPARAM mask, LPARAM key) {
    if (!key) return std::nullopt;
    ShortcutCombo combo;
    for (size_t i = 0; i < modifier_keys.size(); ++i)
        if (mask & (WPARAM{1} << i)) combo.modifiers.push_back(modifier_keys[i]);
    combo.key = static_cast<std::uint32_t>(key);
    combo.label = format_shortcut_label(combo.modifiers, combo.key);
    return combo;
}
} // namespace timetransle::controller
