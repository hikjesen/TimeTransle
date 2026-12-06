#pragma once
#include <optional>
#include <string>
namespace timetransle::controller {
std::optional<std::string> cached_process_icon(const std::wstring& path);
std::string extract_process_icon_data_url(const std::wstring& path);
}
