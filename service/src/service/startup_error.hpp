#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace llavon::service {

inline constexpr wchar_t startup_error_title[] = L"拉風輸入法啟動失敗";
std::wstring startup_error_text(std::string_view reason, const std::filesystem::path& model);
void show_startup_error(std::string_view reason, const std::filesystem::path& model) noexcept;

} // namespace llavon::service
