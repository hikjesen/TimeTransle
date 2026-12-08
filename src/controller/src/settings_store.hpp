#pragma once

#include <Windows.h>
#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>
#include <nlohmann/json_fwd.hpp>

namespace timetransle::controller {
struct ShortcutCombo {
    std::vector<std::uint32_t> modifiers;
    std::uint32_t key{};
    std::string label;
};

std::string format_shortcut_label(const std::vector<std::uint32_t>& modifiers, std::uint32_t key);
void to_json(nlohmann::json& json, const ShortcutCombo& combo);

struct ShortcutBindings {
    std::optional<ShortcutCombo> preset1{ShortcutCombo{{VK_OEM_3}, VK_F1, "` + F1"}};
    std::optional<ShortcutCombo> preset2{ShortcutCombo{{VK_OEM_3}, VK_F2, "` + F2"}};
    std::optional<ShortcutCombo> preset3{ShortcutCombo{{VK_OEM_3}, VK_F3, "` + F3"}};
    std::optional<ShortcutCombo> togglePause{ShortcutCombo{{VK_OEM_3}, VK_F4, "` + F4"}};
    std::optional<ShortcutCombo> step{ShortcutCombo{{VK_OEM_3}, VK_F6, "` + F6"}};
    std::optional<ShortcutCombo> toggleWindow{ShortcutCombo{{VK_OEM_3}, VK_ESCAPE, "` + Esc"}};
    std::optional<ShortcutCombo> saveState{ShortcutCombo{{VK_OEM_3}, VK_F5, "` + F5"}};
    std::optional<ShortcutCombo> loadState{ShortcutCombo{{VK_OEM_3}, VK_F9, "` + F9"}};
};

struct BindingField {
    const char* name;
    std::optional<ShortcutCombo> ShortcutBindings::* member;
};
inline constexpr BindingField binding_fields[] = {
    {"preset1", &ShortcutBindings::preset1}, {"preset2", &ShortcutBindings::preset2},
    {"preset3", &ShortcutBindings::preset3}, {"togglePause", &ShortcutBindings::togglePause},
    {"step", &ShortcutBindings::step}, {"toggleWindow", &ShortcutBindings::toggleWindow},
    {"saveState", &ShortcutBindings::saveState}, {"loadState", &ShortcutBindings::loadState}
};
inline constexpr std::array<std::uint32_t, 4> modifier_keys{VK_OEM_3, VK_CONTROL, VK_MENU, VK_SHIFT};

struct WindowPlacement {
    bool valid{};
    int x{};
    int y{};
    int size{360};
};
struct AppSettings {
    std::array<double, 3> presets{1.0, 0.4, 2.5};
    double step_ms{16.67};
    bool sleep_scaling{false};
    ShortcutBindings shortcuts;
    WindowPlacement window;
    std::string last_launch_path;
};

nlohmann::json settings_to_json(const AppSettings& settings);
void apply_ui_settings(AppSettings& settings, const nlohmann::json& json);

class SettingsStore {
public:
    SettingsStore();
    AppSettings load() const;
    bool save(const AppSettings& settings) const;
private:
    std::filesystem::path path_;
};
} // namespace timetransle::controller
