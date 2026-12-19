#pragma once

#include <ime-core/core.hpp>

#include <string>
#include <vector>

namespace llavon::service {

struct CustomNameSetting {
    std::u32string name;
    std::vector<std::u16string> readings;

    bool operator==(const CustomNameSetting&) const = default;
};

enum class TaskbarIconColor { system, black, white };

struct UserSettings {
    llavon::ime::core::InferenceDeviceSelection inference;
    std::string model_path;
    std::vector<CustomNameSetting> custom_names;
    bool shift_space_width_toggle_enabled = false;
    bool immediate_conversion_enabled = false;
    bool prefer_non_pronoun_variants = false;
    bool short_term_memory_enabled = false;
    bool gpu_boost_enabled = true;
    bool major_update_notifications_enabled = true;
    TaskbarIconColor taskbar_icon_color = TaskbarIconColor::system;
};

UserSettings load_settings() noexcept;

bool save_inference_settings(
    const llavon::ime::core::InferenceDeviceSelection& selection) noexcept;
bool save_model_path(std::string model_path) noexcept;
bool save_custom_names(
    const std::vector<CustomNameSetting>& custom_names) noexcept;
bool save_shift_space_width_toggle_setting(bool enabled) noexcept;
bool save_immediate_conversion_setting(bool enabled) noexcept;
bool save_pronoun_variant_preference_setting(bool enabled) noexcept;
bool save_short_term_memory_setting(bool enabled) noexcept;
bool save_gpu_boost_setting(bool enabled) noexcept;
bool save_major_update_notifications_setting(bool enabled) noexcept;
bool save_taskbar_icon_color_setting(TaskbarIconColor color) noexcept;

}  // namespace llavon::service
