#include "settings_store.hpp"

#include <algorithm>
#include <fstream>
#include <shlobj.h>
#include <nlohmann/json.hpp>

namespace timetransle::controller {
using Json = nlohmann::json;
namespace {
std::string key_label(std::uint32_t key) {
    switch (key) {
        case VK_CONTROL: return "Ctrl";
        case VK_MENU: return "Alt";
        case VK_SHIFT: return "Shift";
        case VK_OEM_3: return "`";
        case VK_ESCAPE: return "Esc";
        case VK_SPACE: return "Space";
    }
    if (key >= VK_F1 && key <= VK_F24) return "F" + std::to_string(key - VK_F1 + 1);
    if ((key >= '0' && key <= '9') || (key >= 'A' && key <= 'Z'))
        return std::string(1, static_cast<char>(key));
    wchar_t name[64]{};
    const UINT scan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC_EX);
    const LONG bits = static_cast<LONG>(((scan & 255) << 16) | (scan > 255 ? 1U << 24 : 0));
    int length = GetKeyNameTextW(bits, name, 64);
    char utf8[256]{};
    if (length && WideCharToMultiByte(CP_UTF8, 0, name, length, utf8, 255, nullptr, nullptr))
        return utf8;
    return "VK " + std::to_string(key);
}
}

std::string format_shortcut_label(const std::vector<std::uint32_t>& modifiers, std::uint32_t key) {
    std::string label;
    for (auto modifier : modifiers) label += key_label(modifier) + " + ";
    return label + key_label(key);
}

void to_json(Json& json, const ShortcutCombo& combo) {
    json = {{"modifiers", combo.modifiers}, {"key", combo.key}, {"label", combo.label}};
}

Json settings_to_json(const AppSettings& settings) {
    Json bindings = Json::object();
    for (auto field : binding_fields) {
        const auto& combo = settings.shortcuts.*field.member;
        bindings[field.name] = combo ? Json(*combo) : Json(nullptr);
    }
    return {{"presets", settings.presets}, {"stepMs", settings.step_ms},
            {"sleepScaling", settings.sleep_scaling}, {"shortcuts", std::move(bindings)},
            {"lastLaunchPath", settings.last_launch_path}};
}

void apply_ui_settings(AppSettings& settings, const Json& json) {
    if (auto presets = json.find("presets"); presets != json.end() && presets->is_array()) {
        for (size_t i = 0; i < std::min(presets->size(), settings.presets.size()); ++i)
            if ((*presets)[i].is_number())
                settings.presets[i] = std::clamp((*presets)[i].get<double>(), 0.05, 8.0);
    }
    if (auto step = json.find("stepMs"); step != json.end() && step->is_number())
        settings.step_ms = std::clamp(step->get<double>(), 1.0, 1000.0);
    if (auto sleep = json.find("sleepScaling"); sleep != json.end() && sleep->is_boolean())
        settings.sleep_scaling = sleep->get<bool>();
    if (auto path = json.find("lastLaunchPath"); path != json.end() && path->is_string())
        settings.last_launch_path = path->get<std::string>();
    auto shortcuts = json.find("shortcuts");
    if (shortcuts == json.end() || !shortcuts->is_object()) return;
    for (auto field : binding_fields) {
        auto item = shortcuts->find(field.name);
        if (item == shortcuts->end()) continue;
        auto& combo = settings.shortcuts.*field.member;
        if (item->is_null()) {
            combo.reset();
            continue;
        }
        const auto& mods = item->at("modifiers");
        const auto key = item->at("key").get<std::uint32_t>();
        if (!mods.is_array() || !key || key >= 255) continue;
        std::vector<std::uint32_t> modifiers;
        for (auto vk : modifier_keys)
            if (std::find(mods.begin(), mods.end(), vk) != mods.end()) modifiers.push_back(vk);
        combo = ShortcutCombo{modifiers, key, format_shortcut_label(modifiers, key)};
    }
}

SettingsStore::SettingsStore() {
    PWSTR folder{};
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &folder))) {
        path_ = std::filesystem::path(folder) / L"TimeTransle" / L"settings.json";
        CoTaskMemFree(folder);
    }
}

AppSettings SettingsStore::load() const {
    AppSettings settings;
    std::ifstream in(path_);
    if (!in) return settings;
    const auto json = Json::parse(in, nullptr, false);
    if (!json.is_object()) return settings;
    try {
        apply_ui_settings(settings, json);
        if (auto w = json.find("window"); w != json.end() && w->is_object())
            settings.window = {w->value("valid", false), w->value("x", 0), w->value("y", 0),
                               std::clamp(w->value("size", 360), 320, 440)};
    } catch (const Json::exception&) {}
    return settings;
}

bool SettingsStore::save(const AppSettings& settings) const {
    if (path_.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    if (ec) return false;
    auto json = settings_to_json(settings);
    const auto& w = settings.window;
    json["window"] = {{"valid", w.valid}, {"x", w.x}, {"y", w.y}, {"size", w.size}};
    const auto temp = path_.wstring() + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    std::ofstream out{std::filesystem::path(temp)};
    out << json.dump(2);
    out.close();
    if (out && MoveFileExW(temp.c_str(), path_.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    DeleteFileW(temp.c_str());
    return false;
}
} // namespace timetransle::controller
