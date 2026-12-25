#pragma once

#include "settings_configuration.hpp"
#include "lora_history_tree.hpp"
#include "update_checker.hpp"
#include "update_installer.hpp"

#include <windows.h>
#include <winrt/Microsoft.UI.Content.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/base.h>

#include <memory>
#include <atomic>
#include <optional>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace llavon::settings {

class SettingsWindow final {
public:
    explicit SettingsWindow(SettingsConfiguration configuration);
    SettingsWindow(const SettingsWindow&) = delete;
    SettingsWindow& operator=(const SettingsWindow&) = delete;
    ~SettingsWindow();

    bool create(HINSTANCE instance);
    void show() noexcept;
    void set_pending_count(std::size_t count);
    void hide() const noexcept;
    void destroy() noexcept;

private:
    struct CustomNameEntry;

    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);

    void initialize_xaml_island();
    void build_page();
    void browse_model_file();
    void save_model_path();
    void switch_to_default_model();
    void update_default_model_button();
    void update_model_path_save_state();
    void show_active_inference();
    void apply_inference_setting();
    void update_inference_save_state();
    void add_custom_name_row(
        std::u16string name = {}, std::vector<std::u16string> readings = {});
    void remove_custom_name_row(
        const winrt::Microsoft::UI::Xaml::Controls::Button& remove_button);
    void refresh_custom_name_pronunciations(
        const winrt::Microsoft::UI::Xaml::Controls::TextBox& name_box);
    void save_custom_names();
    void update_custom_names_save_state();
    void refresh_pending_summary();
    void show_lora_training_dialog();
    void show_model_history_tree();
    void show_history_picker(
        const winrt::Microsoft::UI::Xaml::Controls::Button& anchor,
        std::vector<LoraHistoryRunView> history,
        std::int64_t selected_id,
        std::int64_t applied_id,
        LoraHistoryTreeAction action,
        std::optional<LoraHistoryBaseView> current_base,
        std::vector<LoraHistoryBaseView> catalog,
        std::function<void(std::int64_t)> on_action,
        LoraHistoryGeneration legacy = {});
    void close_history_picker();
    bool begin_lora_history_operation(std::u16string model_path,
        std::function<bool(std::u16string_view)> operation, bool apply_model,
        std::function<void(bool)> finished);
    bool load_training_items(std::u16string_view password = {}, std::int64_t base_run_id = 0);
    void refresh_protection_controls();
    void bind_short_term_memory();
    void refresh_short_term_memory();
    using PasswordAction =
        std::function<winrt::Windows::Foundation::IAsyncOperation<bool>(std::u16string_view)>;
    void show_password_dialog(bool setup, PasswordAction action,
                              bool clean_datasets = false,
                              std::function<void()> on_success = {});
    winrt::Windows::Foundation::IAsyncOperation<bool> run_in_background(
        std::function<bool()> work);
    bool updating_protection_ = false;
    bool password_dialog_open_ = false;
    bool password_dialog_closing_ = false;
    std::function<void()> reopen_password_dialog_;
    std::function<void()> close_lora_dialog_;
    bool collect_custom_names(std::vector<CustomNameEntry>& entries) const;
    const std::vector<std::u16string>& lookup_bopomofo(char32_t character) const;
    void begin_update_check();
    void apply_update_result(UpdateCheckResult result);
    void begin_update_install(ReleaseChannel channel);
    void start_update_download(ReleaseChannel channel);
    void set_update_controls_enabled(bool enabled);
    void apply_update_install_event(UpdateInstallEvent event);
    void deactivate_update_target() noexcept;
    void discard_pending_update_results() noexcept;
    void resize_island() const noexcept;
    void update_theme();
    void close_xaml() noexcept;

    enum class UpdateStatusTone {
        secondary,
        update_available,
        success,
        information,
        error,
    };

    struct UpdateChannelRow {
        winrt::Microsoft::UI::Xaml::Controls::TextBlock status{nullptr};
        winrt::Microsoft::UI::Xaml::Controls::Button install{nullptr};
        std::optional<SetupAsset> setup;
    };

    static void paint_status_tone(const winrt::Microsoft::UI::Xaml::Controls::TextBlock& status,
                                  UpdateStatusTone tone);
    void show_channel_result(ChannelCheckResult result);
    UpdateChannelRow& update_row(ReleaseChannel channel) noexcept;

    HWND window_ = nullptr;
    HWND island_window_ = nullptr;
    winrt::Microsoft::UI::Xaml::Hosting::DesktopWindowXamlSource xaml_source_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Grid shell_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Grid history_picker_overlay_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::ContentControl history_picker_tree_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::ScrollViewer history_picker_graph_view_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button history_picker_anchor_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button history_picker_prepare_button_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button history_picker_close_button_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Grid history_picker_progress_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock history_picker_status_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button history_picker_apply_button_{nullptr};
    std::u16string history_picker_prepared_model_path_;
    bool history_picker_new_export_ = false;
    bool lora_dialog_open_ = false;
    bool restoring_lora_model_ = false;
    std::jthread lora_restore_worker_;
    std::shared_ptr<std::atomic_bool> restore_ui_alive_ =
        std::make_shared<std::atomic_bool>(true);
    std::shared_ptr<std::atomic_size_t> background_operations_ =
        std::make_shared<std::atomic_size_t>(0);
    winrt::Microsoft::UI::Xaml::DispatcherTimer lora_dialog_timer_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock lora_note_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBox model_path_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button browse_model_button_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button default_model_button_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button model_history_button_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button save_model_button_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock model_note_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock active_device_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::ToolTip active_device_tooltip_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::ComboBox inference_device_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button apply_inference_button_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button update_button_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock update_status_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock note_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::StackPanel custom_names_panel_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button add_custom_name_button_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button save_custom_names_button_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock custom_names_note_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock pending_summary_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::ToggleSwitch encrypted_recording_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::ToggleSwitch short_term_memory_{nullptr};
    std::size_t pending_count_ = 0;
    bool dark_theme_ = false;
    SettingsConfiguration configuration_;
    std::vector<InferenceDeviceOption> inference_options_;

    struct CustomNameEntry {
        std::u16string name;
        std::vector<std::u16string> readings;

        bool operator==(const CustomNameEntry&) const = default;
    };

    struct CustomNameRow {
        winrt::Microsoft::UI::Xaml::Controls::Grid container{nullptr};
        winrt::Microsoft::UI::Xaml::Controls::TextBox name{nullptr};
        winrt::Microsoft::UI::Xaml::Controls::StackPanel pronunciations{nullptr};
        winrt::Microsoft::UI::Xaml::Controls::Button remove_button{nullptr};
        std::vector<winrt::Microsoft::UI::Xaml::Controls::ComboBox> reading_choices;
        bool missing_pronunciation = false;
    };

    std::vector<CustomNameRow> custom_name_rows_;
    std::vector<CustomNameEntry> saved_custom_names_;

    struct UpdateNotificationTarget;
    std::shared_ptr<UpdateNotificationTarget> update_target_;
    UpdateChecker update_checker_;
    UpdateInstaller update_installer_;
    UpdateChannelRow stable_update_;
    UpdateChannelRow rolling_update_;
    std::optional<ReleaseChannel> install_after_check_;
};

}  // namespace llavon::settings
