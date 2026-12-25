#include "settings_window.hpp"

#include "../resource.h"
#include "settings_resources.h"
#include "lora_history_tree.hpp"
#include "../ui/xaml_resource.hpp"
#include "../service/lora_training_presets.hpp"
#include "../service/lora_dataset_builder.hpp"

#include <dwmapi.h>
#include <shobjidl_core.h>
#include <winrt/Microsoft.UI.Interop.h>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <rfl/json.hpp>
#include <utf8/cpp20.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstddef>
#include <coroutine>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <format>
#include <iomanip>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Windows.UI.ViewManagement.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Automation.Peers.h>
#include <winrt/Microsoft.UI.Xaml.Automation.Provider.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Data.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Markup.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Windows.UI.h>

namespace llavon::settings {

extern "C" IMAGE_DOS_HEADER __ImageBase;

struct SettingsWindow::UpdateNotificationTarget {
    std::mutex mutex;
    HWND window = nullptr;
};

namespace {

using namespace winrt::Windows::UI::Text;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Controls::Primitives;
using namespace winrt::Microsoft::UI::Xaml::Media;

constexpr wchar_t window_class_name[] = L"LlavonImeSettingsWindow";
constexpr UINT update_result_message = WM_APP + 10;
constexpr UINT update_install_message = WM_APP + 11;
constexpr UINT history_preview_message = WM_APP + 12;
constexpr int window_width = 860;
constexpr int window_height = 760;
constexpr double page_leading_share = 2.0 / 3.0;
constexpr double body_text_size = 14;
constexpr double caption_text_size = 12;
constexpr std::size_t training_page_size = 100;

std::optional<std::filesystem::path> training_export_destination(HWND owner) {
    winrt::com_ptr<IFileSaveDialog> dialog;
    winrt::check_hresult(CoCreateInstance(CLSID_FileSaveDialog, nullptr,
        CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.put())));
    DWORD options = 0;
    winrt::check_hresult(dialog->GetOptions(&options));
    winrt::check_hresult(dialog->SetOptions(options | FOS_FORCEFILESYSTEM |
        FOS_PATHMUSTEXIST | FOS_OVERWRITEPROMPT | FOS_STRICTFILETYPES | FOS_DONTADDTORECENT));
    const COMDLG_FILTERSPEC filters[] = {{L"JSON 訓練資料 (*.json)", L"*.json"}};
    winrt::check_hresult(dialog->SetFileTypes(static_cast<UINT>(std::size(filters)), filters));
    winrt::check_hresult(dialog->SetDefaultExtension(L"json"));
    winrt::check_hresult(dialog->SetFileName(L"llavon-training-data.json"));
    winrt::check_hresult(dialog->SetTitle(L"匯出訓練資料"));
    const auto shown = dialog->Show(owner);
    if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return std::nullopt;
    winrt::check_hresult(shown);
    winrt::com_ptr<IShellItem> item;
    winrt::check_hresult(dialog->GetResult(item.put()));
    PWSTR selected_path = nullptr;
    winrt::check_hresult(item->GetDisplayName(SIGDN_FILESYSPATH, &selected_path));
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned_path(selected_path, CoTaskMemFree);
    return std::filesystem::path(owned_path.get());
}

// The pinned C++/WinRT version has no resume_foreground overload for WinUI's
// DispatcherQueue. Always enqueue so XAML event dispatch can unwind first.
struct ResumeOnDispatcher {
    winrt::Microsoft::UI::Dispatching::DispatcherQueue dispatcher;
    bool queued = false;

    bool await_ready() const noexcept { return false; }
    bool await_resume() const noexcept { return queued; }
    bool await_suspend(std::coroutine_handle<> continuation) noexcept {
        try {
            const auto queue = dispatcher;
            return queue.TryEnqueue([this, continuation] {
                queued = true;
                continuation.resume();
            });
        } catch (...) {
            return false;
        }
    }
};

std::wstring training_count_label(std::size_t count) {
    return L"共 " + std::to_wstring(count) + L" 筆";
}

enum class SetupIcon : std::uint32_t { ready, update, attention, inactive };

void show_setup_icon(const Grid& icons, SetupIcon icon) {
    const auto children = icons.Children();
    for (std::uint32_t index = 0; index < children.Size(); ++index) {
        children.GetAt(index).Visibility(index == std::to_underlying(icon)
            ? Visibility::Visible : Visibility::Collapsed);
    }
}

SolidColorBrush solid_brush(std::uint8_t red, std::uint8_t green, std::uint8_t blue) {
    return SolidColorBrush(winrt::Windows::UI::Color{255, red, green, blue});
}

Style settings_style(const wchar_t* key) {
    return Application::Current().Resources().Lookup(winrt::box_value(key)).as<Style>();
}

void bind_setting_toggle(const ToggleSwitch& toggle, const TextBlock& failure_note,
                         bool initial, std::function<bool(bool)> save,
                         const wchar_t* failure) {
    auto saved = std::make_shared<bool>(initial);
    toggle.IsOn(initial);
    toggle.Toggled([failure_note, saved, save = std::move(save), failure](
                       const auto& sender, const auto&) {
        const auto toggle = sender.template as<ToggleSwitch>();
        const bool enabled = toggle.IsOn();
        if (enabled == *saved) return;
        if (save(enabled)) {
            *saved = enabled;
            failure_note.Visibility(Visibility::Collapsed);
            return;
        }
        toggle.IsOn(*saved);
        failure_note.Text(failure);
        failure_note.Visibility(Visibility::Visible);
    });
}

// ComboBox item order matches the enumerator order.
void bind_taskbar_icon_color(const ComboBox& choice, const TextBlock& failure_note,
                             TaskbarIconColor initial,
                             std::function<bool(TaskbarIconColor)> save) {
    auto saved = std::make_shared<TaskbarIconColor>(initial);
    choice.SelectedIndex(static_cast<std::int32_t>(std::to_underlying(initial)));
    choice.SelectionChanged([failure_note, saved, save = std::move(save)](
                                const auto& sender, const auto&) {
        const auto choice = sender.template as<ComboBox>();
        if (choice.SelectedIndex() < 0) return;
        const auto color = static_cast<TaskbarIconColor>(choice.SelectedIndex());
        if (color == *saved) return;
        if (save(color)) {
            *saved = color;
            failure_note.Visibility(Visibility::Collapsed);
            return;
        }
        choice.SelectedIndex(static_cast<std::int32_t>(std::to_underlying(*saved)));
        failure_note.Text(L"無法儲存工作列圖示顏色，請稍後再試。");
        failure_note.Visibility(Visibility::Visible);
    });
}

void bind_toggle_state(const ToggleSwitch& toggle, const TextBlock& state) {
    const auto show = [state](bool on) { state.Text(on ? L"開啟" : L"關閉"); };
    show(toggle.IsOn());
    toggle.Toggled([show](const auto& sender, const auto&) {
        show(sender.template as<ToggleSwitch>().IsOn());
    });
}

TextBlock make_text(const wchar_t* value, double size, FontWeight weight = FontWeights::Normal()) {
    TextBlock block;
    block.Text(value);
    block.FontFamily(FontFamily(L"Microsoft JhengHei UI"));
    block.FontSize(size);
    block.FontWeight(weight);
    block.TextWrapping(TextWrapping::Wrap);
    return block;
}

std::optional<std::vector<TrainingDataOption>> fetch_training_items(
    const std::function<std::optional<std::vector<TrainingDataOption>>(
        std::u16string_view, std::int64_t)>& load,
    std::u16string_view password, std::int64_t base_run_id) {
    return load ? load(password, base_run_id) : std::nullopt;
}

std::wstring utc8_timestamp(std::u16string_view value) {
    const std::string source = utf8::utf16to8(std::u16string(value));
    std::chrono::sys_time<std::chrono::milliseconds> utc;
    std::istringstream input(source);
    std::chrono::from_stream(input, "%FT%TZ", utc);
    if (input.fail()) {
        std::wstring fallback;
        fallback.reserve(value.size());
        std::ranges::transform(value, std::back_inserter(fallback),
            [](char16_t character) { return static_cast<wchar_t>(character); });
        return fallback;
    }
    return std::format(L"{:%Y/%m/%d %H:%M}",
        std::chrono::floor<std::chrono::minutes>(utc + std::chrono::hours{8}));
}

std::vector<LoraHistoryRunView> load_lora_history_snapshot(
    const SettingsConfiguration& configuration) {
    if (!configuration.actions.load_lora_history) return {};
    const auto raw = configuration.actions.load_lora_history();
    std::vector<LoraHistoryRunView> history;
    history.reserve(raw.size());
    for (std::size_t index = 0; index < raw.size(); ++index) {
        const auto& run = raw[index];
        history.push_back(LoraHistoryRunView{
            .id = run.id,
            .parent_id = run.parent_id,
            .base_model_fingerprint = run.base_model_fingerprint,
            .base_model_revision = run.base_model_revision,
            .completed_local = utc8_timestamp(utf8::utf8to16(run.completed_at_utc)),
            .output_model_path = run.output_model_path.u16string(),
            .record_count = run.record_count,
            .cumulative_record_count = run.cumulative_record_count,
            .optimizer_steps = run.optimizer_steps,
            .rank = run.rank,
            .alpha = run.alpha,
            .dropout = run.dropout,
            .target_modules = run.target_modules,
            .training_request_json = run.training_request_json,
        });
    }
    return history;
}

std::vector<LoraHistoryBaseView> load_lora_base_models_snapshot(
    const SettingsConfiguration& configuration) {
    if (!configuration.actions.load_lora_base_models) return {};
    const auto raw = configuration.actions.load_lora_base_models();
    std::vector<LoraHistoryBaseView> result;
    result.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        result.push_back(LoraHistoryBaseView{
            .fingerprint = raw[i].fingerprint,
            .revision = raw[i].revision,
            .output_model_path = raw[i].output_model_path.u16string(),
            .generation = raw[i].model_repository == service::lora_model_repository
                ? LoraModelGeneration::current : LoraModelGeneration::legacy,
        });
    }
    return result;
}

std::optional<LoraHistoryBaseView> current_lora_base(
    const SettingsConfiguration& configuration) {
    if (!configuration.actions.get_lora_status) return std::nullopt;
    const auto status = configuration.actions.get_lora_status();
    if (!status || status->base_model_fingerprint.empty() || status->model_revision.empty()) {
        return std::nullopt;
    }
    return LoraHistoryBaseView{
        .fingerprint = status->base_model_fingerprint,
        .revision = utf8::utf16to8(status->model_revision),
        .output_model_path = status->base_model_output_path,
        .generation = LoraModelGeneration::current,
    };
}

LoraHistoryGeneration load_lora_history_generation(
    const SettingsConfiguration& configuration,
    const std::optional<LoraHistoryBaseView>& current_base,
    LoraModelGeneration generation) {
    return lora_history_generation(load_lora_history_snapshot(configuration),
        load_lora_base_models_snapshot(configuration), current_base, generation);
}

std::int64_t applied_history_id(
    const std::vector<LoraHistoryRunView>& history,
    std::u16string_view model_path,
    std::u16string_view base_model_path,
    std::optional<LoraHistoryBaseView> current_base = std::nullopt,
    const std::vector<LoraHistoryBaseView>& catalog = {}) {
    const auto active = std::filesystem::path(model_path).lexically_normal();
    for (const auto& run : history) {
        if (!run.output_model_path.empty() &&
            std::filesystem::path(run.output_model_path).lexically_normal() == active)
            return run.id;
    }
    for (const auto& base : lora_history_bases(
            history, std::move(current_base), catalog)) {
        if (!base.output_model_path.empty() &&
            std::filesystem::path(base.output_model_path).lexically_normal() == active)
            return base.id;
        const auto source = std::ranges::find_if(history, [&](const auto& run) {
            return run.base_model_fingerprint == base.fingerprint;
        });
        const auto path_source = source != history.end() ? source : history.begin();
        if (path_source != history.end()) {
            const auto base_path = std::filesystem::path(path_source->output_model_path)
                .parent_path().parent_path() /
                (L"base-" + std::wstring(base.fingerprint.begin(),
                                          base.fingerprint.end())) /
                L"base-Q4_K_M.gguf";
            if (base_path.lexically_normal() == active) return base.id;
        }
    }
    if (!base_model_path.empty() &&
        std::filesystem::path(base_model_path).lexically_normal() == active) return 0;
    return -1;
}

template <typename T>
T named(const FrameworkElement& root, const wchar_t* name) {
    const auto element = root.FindName(name);
    if (!element) winrt::throw_hresult(E_INVALIDARG);
    return element.as<T>();
}

bool system_uses_dark_theme() {
    const auto foreground = winrt::Windows::UI::ViewManagement::UISettings().GetColorValue(
        winrt::Windows::UI::ViewManagement::UIColorType::Foreground);
    return 5u * foreground.G + 2u * foreground.R + foreground.B > 8u * 128u;
}

std::wstring build_identity(
    std::optional<std::wstring_view> release_version, std::wstring_view commit) {
    const std::wstring name = release_version ? std::wstring(*release_version) : L"開發版本";
    if (commit == L"unknown" || commit.size() < 7) {
        return name;
    }
    return name + L"（" + std::wstring(commit.substr(0, 7)) + L"）";
}

const char16_t* backend_label(InferenceBackend backend) {
    switch (backend) {
    case InferenceBackend::cuda:
        return u"CUDA";
    case InferenceBackend::vulkan:
        return u"Vulkan";
    case InferenceBackend::cpu:
        return u"CPU";
    default:
        return u"自動";
    }
}

std::u16string device_label(const InferenceDeviceOption& device) {
    std::u16string label = !device.description.empty() ? device.description : device.name;
    if (label.empty()) label = device.device_id;
    label += u"（";
    label += backend_label(device.backend);
    if (device.backend != InferenceBackend::cpu && device.memory_total != 0) {
        label += u"，";
        std::ostringstream memory;
        memory << std::fixed << std::setprecision(1)
               << static_cast<double>(device.memory_total) / 1024.0 / 1024.0 / 1024.0
               << " GiB";
        label += utf8::utf8to16(memory.str());
    }
    label += u"）";
    return label;
}

std::u16string trim(std::u16string value) {
    const auto is_space = [](char16_t character) {
        return std::iswspace(static_cast<wchar_t>(character)) != 0;
    };
    const auto first = std::find_if_not(value.begin(), value.end(), is_space);
    const auto last = std::find_if_not(value.rbegin(), value.rend(), is_space).base();
    if (first >= last) return {};
    return std::u16string(first, last);
}

std::u16string to_utf16(const winrt::hstring& value) {
    return std::u16string(value.begin(), value.end());
}

winrt::hstring to_hstring(std::u16string_view value) {
    if (value.size() > std::numeric_limits<std::uint32_t>::max()) {
        throw std::length_error("text is too long for Windows Runtime");
    }
    if (value.empty()) return {};

    std::vector<wchar_t> buffer(value.size());
    std::ranges::transform(value, buffer.begin(), [](char16_t code_unit) {
        return static_cast<wchar_t>(code_unit);
    });
    return winrt::hstring(buffer.data(), static_cast<std::uint32_t>(buffer.size()));
}

struct DisplayCharacter {
    char32_t value = 0;
    std::u16string text;
};

std::optional<std::vector<DisplayCharacter>> split_characters(
    const std::u16string& text) {
    std::vector<DisplayCharacter> result;
    try {
        for (auto position = text.cbegin(); position != text.cend();) {
            const auto start = position;
            const char32_t value = utf8::next16(position, text.cend());
            result.push_back(DisplayCharacter{
                .value = value,
                .text = std::u16string(start, position),
            });
        }
    } catch (const utf8::exception&) {
        return std::nullopt;
    }
    return result;
}

std::u16string display_tail(const std::vector<DisplayCharacter>& characters,
                            std::size_t maximum) {
    const std::size_t omitted = characters.size() > maximum
        ? characters.size() - maximum : 0;
    std::u16string result = omitted ? u"…" : u"";
    for (std::size_t index = omitted; index < characters.size(); ++index) {
        result += characters[index].text;
    }
    return result;
}

std::vector<std::u16string> split_reading_tokens(std::u16string_view reading) {
    std::vector<std::u16string> result;
    for (std::size_t position = 0; position < reading.size();) {
        while (position < reading.size() &&
               std::iswspace(static_cast<wchar_t>(reading[position]))) {
            ++position;
        }
        const std::size_t start = position;
        while (position < reading.size() &&
               !std::iswspace(static_cast<wchar_t>(reading[position]))) {
            ++position;
        }
        if (position != start) result.emplace_back(reading.substr(start, position - start));
    }
    return result;
}

void render_training_item(const TrainingDataOption& item, const Grid& root,
                          const FrameworkElement& owner, bool dark) {
    constexpr std::size_t maximum_context_characters = 14;
    constexpr std::size_t maximum_answer_characters = 14;
    const auto characters = split_characters(item.answer);
    const auto context_characters = split_characters(item.context);
    const auto context = named<TextBlock>(root, L"ContextText");
    context.Text(to_hstring(context_characters
        ? display_tail(*context_characters, maximum_context_characters)
        : item.context));
    context.Visibility(item.context.empty() ? Visibility::Collapsed : Visibility::Visible);

    const bool inline_context = context_characters && characters &&
        !context_characters->empty() && context_characters->size() <= 6 &&
        characters->size() <= 7;
    const bool truncated =
        (context_characters && context_characters->size() > maximum_context_characters) ||
        (characters && characters->size() > maximum_answer_characters);
    if (truncated) {
        const auto tooltip = ui::load_xaml_resource(IDR_LORA_ITEM_TOOLTIP_XAML).as<ToolTip>();
        const auto tooltip_root = tooltip.as<FrameworkElement>();
        const auto full_context = named<TextBlock>(tooltip_root, L"FullContext");
        full_context.Text(to_hstring(item.context));
        full_context.Visibility(item.context.empty() ? Visibility::Collapsed : Visibility::Visible);
        named<TextBlock>(tooltip_root, L"FullAnswer").Text(to_hstring(
            item.context.empty() ? item.answer : u"→ " + item.answer));
        const auto full_reading = named<TextBlock>(tooltip_root, L"FullReading");
        full_reading.Text(item.reading.empty() ? L"" : to_hstring(u"[" + item.reading + u"]"));
        full_reading.Visibility(item.reading.empty() ? Visibility::Collapsed : Visibility::Visible);
        ToolTipService::SetToolTip(owner, tooltip);
    } else {
        ToolTipService::SetToolTip(owner, nullptr);
    }
    const auto highlight = named<Border>(root, L"AnswerHighlight");
    highlight.Background(dark ? solid_brush(35, 56, 77) : solid_brush(228, 240, 252));
    highlight.BorderBrush(dark ? solid_brush(67, 106, 140) : solid_brush(193, 221, 247));
    Grid::SetRow(highlight, item.context.empty() || inline_context ? 0 : 1);
    Grid::SetColumn(highlight, inline_context ? 1 : 0);
    Grid::SetColumnSpan(highlight, inline_context ? 1 : 2);
    Grid::SetRow(named<TextBlock>(root, L"RevisedTag"),
                 item.context.empty() || inline_context ? 1 : 2);
    const auto lines = named<StackPanel>(root, L"AnswerLines");
    const auto fallback_answer = named<TextBlock>(root, L"AnswerFallback");
    lines.Children().Clear();

    const auto readings = split_reading_tokens(item.reading);
    if (characters && !characters->empty()) {
        fallback_answer.Visibility(Visibility::Collapsed);
        lines.Visibility(Visibility::Visible);
        const bool aligned = characters->size() == readings.size();
        const std::size_t omitted = characters->size() > maximum_answer_characters
            ? characters->size() - maximum_answer_characters : 0;
        const std::size_t visible_count = characters->size() - omitted + (omitted ? 1 : 0);
        const std::size_t characters_per_line = inline_context ? 7 : 9;
        StackPanel line{nullptr};
        for (std::size_t index = 0; index < visible_count; ++index) {
            if (index % characters_per_line == 0) {
                line = StackPanel();
                line.Orientation(Orientation::Horizontal);
                lines.Children().Append(line);
            }
            auto cell = ui::load_xaml_resource(IDR_LORA_RUBY_CELL_XAML).as<Grid>();
            const bool ellipsis = omitted && index == 0;
            if (ellipsis) {
                named<TextBlock>(cell, L"Character").Text(L"…");
            } else {
                const std::size_t source_index = omitted + index - (omitted ? 1 : 0);
                const auto& character = (*characters)[source_index].text;
                named<TextBlock>(cell, L"Character").Text(to_hstring(character));
                named<TextBlock>(cell, L"Reading").Text(
                    aligned && readings[source_index] != character
                        ? to_hstring(readings[source_index]) : L"");
            }
            line.Children().Append(cell);
        }
    } else {
        lines.Visibility(Visibility::Collapsed);
        fallback_answer.Text(to_hstring(item.answer));
        fallback_answer.Visibility(Visibility::Visible);
    }
    named<TextBlock>(root, L"RevisedTag").Visibility(
        item.revice ? Visibility::Visible : Visibility::Collapsed);
}

std::filesystem::path module_directory() {
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        const DWORD copied = GetModuleFileNameW(
            reinterpret_cast<HMODULE>(&__ImageBase), buffer.data(),
            static_cast<DWORD>(buffer.size()));
        if (copied == 0) return {};
        if (copied < buffer.size() - 1) {
            buffer.resize(copied);
            return std::filesystem::path(buffer).parent_path();
        }
        buffer.resize(buffer.size() * 2);
    }
}

std::filesystem::path resolve_bopomofo_table_path() {
    std::vector<std::filesystem::path> candidates;

    const DWORD environment_size = GetEnvironmentVariableW(L"LLAVON_IME_TABLES_DIR", nullptr, 0);
    if (environment_size != 0) {
        std::wstring tables_directory(environment_size, L'\0');
        const DWORD copied = GetEnvironmentVariableW(
            L"LLAVON_IME_TABLES_DIR", tables_directory.data(), environment_size);
        if (copied != 0) {
            tables_directory.resize(copied);
            candidates.emplace_back(
                std::filesystem::path(tables_directory) / L"bopomofo_char.json");
        }
    }

    const auto directory = module_directory();
    if (!directory.empty()) {
        candidates.emplace_back(directory.parent_path() / L"tables" / L"bopomofo_char.json");
        candidates.emplace_back(directory.parent_path().parent_path().parent_path() /
                                L"ime-core" / L"table" / L"bopomofo_char.json");
    }
    candidates.emplace_back(
        std::filesystem::current_path() / L"ime-core" / L"table" / L"bopomofo_char.json");

    std::error_code error;
    for (const auto& candidate : candidates) {
        if (std::filesystem::is_regular_file(candidate, error)) {
            return candidate;
        }
        error.clear();
    }
    return {};
}

class BopomofoTable final {
public:
    static const BopomofoTable& instance() {
        static const BopomofoTable table;
        return table;
    }

    const std::vector<std::u16string>& lookup(char32_t character) const {
        static const std::vector<std::u16string> empty;
        const auto found = readings_.find(character);
        return found == readings_.end() ? empty : found->second;
    }

private:
    BopomofoTable() noexcept {
        try {
            const auto path = resolve_bopomofo_table_path();
            if (path.empty()) return;

            std::ifstream input(path, std::ios::binary);
            if (!input) return;
            const std::string body{
                std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
            auto parsed = rfl::json::read<
                std::unordered_map<std::string, std::vector<std::string>>>(body);
            auto mapping = std::move(parsed).value();
            std::unordered_map<char32_t, std::vector<std::pair<std::size_t, std::u16string>>>
                candidates;
            for (const auto& [reading_utf8, characters] : mapping) {
                const std::u16string reading = utf8::utf8to16(reading_utf8);
                if (reading.empty()) continue;
                for (std::size_t rank = 0; rank < characters.size(); ++rank) {
                    const auto code_points = utf8::utf8to32(characters[rank]);
                    if (code_points.size() == 1) {
                        candidates[code_points.front()].emplace_back(rank, reading);
                    }
                }
            }

            for (auto& [character, choices] : candidates) {
                std::ranges::sort(choices, [](const auto& left, const auto& right) {
                    return left.first != right.first ? left.first < right.first
                                                     : left.second < right.second;
                });
                auto& readings = readings_[character];
                for (auto& [rank, reading] : choices) {
                    static_cast<void>(rank);
                    if (std::ranges::find(readings, reading) == readings.end()) {
                        readings.push_back(std::move(reading));
                    }
                }
            }
        } catch (...) {
            readings_.clear();
        }
    }

    std::unordered_map<char32_t, std::vector<std::u16string>> readings_;
};

}  // namespace

SettingsWindow::SettingsWindow(SettingsConfiguration configuration)
    : configuration_(std::move(configuration)) {}

SettingsWindow::~SettingsWindow() {
    destroy();
}

bool SettingsWindow::create(HINSTANCE instance) {
    if (window_) {
        return true;
    }
    restore_ui_alive_ = std::make_shared<std::atomic_bool>(true);

    WNDCLASSEXW window_class{sizeof(window_class)};
    window_class.style = CS_HREDRAW | CS_VREDRAW;
    window_class.lpfnWndProc = window_proc;
    window_class.hInstance = instance;
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.hIcon =
        LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_LLAVON_TRAY));
    if (!window_class.hIcon) {
        window_class.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    }
    window_class.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    window_class.lpszClassName = window_class_name;
    window_class.hIconSm = window_class.hIcon;

    if (!RegisterClassExW(&window_class) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    window_ = CreateWindowExW(0, window_class_name, L"拉風輸入法設定", WS_OVERLAPPEDWINDOW,
                              CW_USEDEFAULT, CW_USEDEFAULT, 0, 0, nullptr, nullptr, instance, this);
    if (!window_) {
        return false;
    }
    const auto dpi = static_cast<int>(GetDpiForWindow(window_));
    SetWindowPos(window_, nullptr, 0, 0,
                 MulDiv(window_width, dpi, USER_DEFAULT_SCREEN_DPI),
                 MulDiv(window_height, dpi, USER_DEFAULT_SCREEN_DPI),
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

    update_target_ = std::make_shared<UpdateNotificationTarget>();
    update_target_->window = window_;

    try {
        initialize_xaml_island();
        build_page();
        update_theme();
    } catch (...) {
        destroy();
        throw;
    }
    return true;
}

void SettingsWindow::show() noexcept {
    if (!window_) {
        return;
    }
    if (IsIconic(window_)) {
        ShowWindow(window_, SW_RESTORE);
    }
    // An explicit settings request must not inherit the service launcher's
    // STARTUPINFO show state, which can override the first ShowWindow call.
    SetWindowPos(window_, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_SHOWWINDOW);
    SetForegroundWindow(window_);
    try {
        if (xaml_source_ && !xaml_source_.HasFocus()) {
            named<ScrollViewer>(shell_, L"PageScrollViewer").Focus(FocusState::Programmatic);
        }
    } catch (...) {
        OutputDebugStringW(L"[settings-ui] unable to focus WinUI island\n");
    }
    if (!update_installer_.installing()) begin_update_check();
}

void SettingsWindow::set_pending_count(std::size_t count) {
    pending_count_ = count;
    refresh_pending_summary();
}

void SettingsWindow::refresh_pending_summary() {
    if (!pending_summary_ || !encrypted_recording_) return;
    pending_summary_.Text(std::format(L"尚未訓練：{} 筆", pending_count_));
    const bool visible = pending_count_ != 0 || encrypted_recording_.IsOn();
    pending_summary_.Visibility(visible ? Visibility::Visible : Visibility::Collapsed);
}

void SettingsWindow::hide() const noexcept {
    if (window_) {
        ShowWindow(window_, SW_HIDE);
    }
}

void SettingsWindow::destroy() noexcept {
    restore_ui_alive_->store(false, std::memory_order_release);
    if (lora_restore_worker_.joinable()) lora_restore_worker_.join();
    for (auto pending = background_operations_->load(std::memory_order_acquire);
         pending != 0; pending = background_operations_->load(std::memory_order_acquire)) {
        background_operations_->wait(pending, std::memory_order_acquire);
    }
    deactivate_update_target();
    discard_pending_update_results();
    hide();
    close_xaml();
    if (window_) {
        const HWND window = window_;
        DestroyWindow(window);
        if (window_ == window) {
            window_ = nullptr;
        }
    }
}

LRESULT CALLBACK SettingsWindow::window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    SettingsWindow* self = nullptr;
    if (message == WM_NCCREATE) {
        const auto create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = static_cast<SettingsWindow*>(create->lpCreateParams);
        self->window_ = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    }
    return self ? self->handle_message(message, wparam, lparam)
                : DefWindowProcW(window, message, wparam, lparam);
}

LRESULT SettingsWindow::handle_message(UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == update_result_message) {
        std::unique_ptr<UpdateCheckResult> result(
            reinterpret_cast<UpdateCheckResult*>(lparam));
        if (result) {
            apply_update_result(std::move(*result));
        }
        return 0;
    }
    if (message == update_install_message) {
        std::unique_ptr<UpdateInstallEvent> event(
            reinterpret_cast<UpdateInstallEvent*>(lparam));
        if (event) apply_update_install_event(std::move(*event));
        return 0;
    }
    if (message == history_preview_message) {
        if (GetEnvironmentVariableW(L"LLAVON_SETTINGS_TREE_PREVIEW", nullptr, 0)) {
            const auto invoke_button = [](const Button& button) {
                const auto peer = winrt::Microsoft::UI::Xaml::Automation::Peers::
                    FrameworkElementAutomationPeer::CreatePeerForElement(button);
                if (const auto invoke = peer.try_as<winrt::Microsoft::UI::Xaml::
                        Automation::Provider::IInvokeProvider>()) invoke.Invoke();
            };
            if (wparam == 0) {
                show_model_history_tree();
            } else if (wparam == 1 && history_picker_prepare_button_) {
                invoke_button(history_picker_prepare_button_);
            } else if (wparam == 2 && history_picker_apply_button_) {
                invoke_button(history_picker_apply_button_);
            }
        }
        return 0;
    }

    switch (message) {
        case WM_CLOSE:
            hide();
            return 0;
        case WM_SIZE:
            resize_island();
            return 0;
        case WM_DPICHANGED: {
            const auto suggested = reinterpret_cast<RECT*>(lparam);
            SetWindowPos(window_, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOACTIVATE | SWP_NOZORDER);
            return 0;
        }
        case WM_SETTINGCHANGE:
        case WM_THEMECHANGED:
        case WM_SYSCOLORCHANGE:
            update_theme();
            return 0;
        case WM_DESTROY:
            close_xaml();
            return 0;
        case WM_NCDESTROY: {
            const HWND window = window_;
            deactivate_update_target();
            discard_pending_update_results();
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            const LRESULT result = DefWindowProcW(window, message, wparam, lparam);
            window_ = nullptr;
            return result;
        }
        default:
            return DefWindowProcW(window_, message, wparam, lparam);
    }
}

void SettingsWindow::initialize_xaml_island() {
    xaml_source_ = Hosting::DesktopWindowXamlSource();
    xaml_source_.Initialize(winrt::Microsoft::UI::GetWindowIdFromWindow(window_));
    island_window_ = winrt::Microsoft::UI::GetWindowFromWindowId(
        xaml_source_.SiteBridge().WindowId());
    resize_island();
}

void SettingsWindow::build_page() {
    shell_ = ui::load_xaml_resource(IDR_SETTINGS_PAGE_XAML).as<Grid>();
    const auto page_content = named<StackPanel>(shell_, L"PageContent");
    const auto page_viewport = named<Grid>(shell_, L"PageViewport");
    page_viewport.SizeChanged([page_content](const auto&, const SizeChangedEventArgs& args) {
        const double spare = std::max(0.0, args.NewSize().Width - page_content.MaxWidth());
        page_content.Margin(ThicknessHelper::FromLengths(
            spare * page_leading_share, 0, spare * (1 - page_leading_share), 0));
    });

    model_path_ = named<TextBox>(shell_, L"ModelPath");
    model_path_.Text(to_hstring(configuration_.model_path));
    model_path_.TextChanged(
        [this](const auto&, const auto&) { update_model_path_save_state(); });
    browse_model_button_ = named<Button>(shell_, L"BrowseModelButton");
    browse_model_button_.Click([this](const auto&, const auto&) { browse_model_file(); });
    default_model_button_ = named<Button>(shell_, L"DefaultModelButton");
    default_model_button_.Click([this](const auto&, const auto&) {
        switch_to_default_model();
    });
    update_default_model_button();
    model_history_button_ = named<Button>(shell_, L"ModelHistoryButton");
    model_history_button_.Click([this](const auto&, const auto&) {
        show_model_history_tree();
    });
    save_model_button_ = named<Button>(shell_, L"SaveModelButton");
    save_model_button_.Click([this](const auto&, const auto&) { save_model_path(); });
    model_note_ = named<TextBlock>(shell_, L"ModelNote");

    active_device_ = named<TextBlock>(shell_, L"ActiveDevice");
    const ToolTip active_tooltip;
    active_device_tooltip_ = active_tooltip;
    ToolTipService::SetToolTip(active_device_, active_tooltip);
    active_device_.PointerEntered([active_tooltip](const auto&, const auto&) {
        active_tooltip.IsOpen(true);
    });
    active_device_.PointerExited([active_tooltip](const auto&, const auto&) {
        active_tooltip.IsOpen(false);
    });

    inference_options_.clear();
    inference_options_.push_back(InferenceDeviceOption{
        .backend = InferenceBackend::automatic,
        .name = u"自動選擇",
    });
    inference_options_.push_back(InferenceDeviceOption{
        .backend = InferenceBackend::cpu,
        .device_type = InferenceDeviceType::cpu,
        .name = u"CPU",
    });
    for (const auto& device : configuration_.devices) {
        if (device.backend == InferenceBackend::cuda ||
            device.backend == InferenceBackend::vulkan) {
            inference_options_.push_back(device);
        }
    }
    bool selected_device_available =
        configuration_.selected_backend == InferenceBackend::automatic ||
        configuration_.selected_backend == InferenceBackend::cpu;
    for (const auto& option : inference_options_) {
        if (option.backend == configuration_.selected_backend &&
            option.device_id == configuration_.selected_device_id) {
            selected_device_available = true;
            break;
        }
    }
    if (!selected_device_available) {
        inference_options_.push_back(InferenceDeviceOption{
            .backend = configuration_.selected_backend,
            .device_id = configuration_.selected_device_id,
            .name = std::u16string(u"原設定：") + backend_label(configuration_.selected_backend) +
                    u" / " + configuration_.selected_device_id + u"（目前不可用）",
        });
    }
    inference_device_ = named<ComboBox>(shell_, L"InferenceDevice");
    show_active_inference();
    inference_device_.Items().Append(winrt::box_value(L"自動選擇（效能最佳）"));
    inference_device_.Items().Append(winrt::box_value(L"CPU"));
    for (std::size_t index = 2; index < inference_options_.size(); ++index) {
        const auto& option = inference_options_[index];
        const bool unavailable = !selected_device_available &&
                                 option.backend == configuration_.selected_backend &&
                                 option.device_id == configuration_.selected_device_id;
        inference_device_.Items().Append(winrt::box_value(
            to_hstring(unavailable ? option.name : device_label(option))));
    }
    std::int32_t selected_index = 0;
    for (std::size_t index = 0; index < inference_options_.size(); ++index) {
        const auto& option = inference_options_[index];
        if (option.backend == configuration_.selected_backend &&
            option.device_id == configuration_.selected_device_id) {
            selected_index = static_cast<std::int32_t>(index);
            break;
        }
    }
    inference_device_.SelectedIndex(selected_index);
    inference_device_.SelectionChanged(
        [this](const auto&, const auto&) { update_inference_save_state(); });
    apply_inference_button_ = named<Button>(shell_, L"ApplyInferenceButton");
    apply_inference_button_.Click([this](const auto&, const auto&) { apply_inference_setting(); });
    note_ = named<TextBlock>(shell_, L"InferenceNote");

    bind_setting_toggle(
        named<ToggleSwitch>(shell_, L"GpuBoostToggle"), named<TextBlock>(shell_, L"GpuBoostNote"),
        configuration_.gpu_boost_enabled,
        [this](bool enabled) {
            return configuration_.actions.save_gpu_boost &&
                   configuration_.actions.save_gpu_boost(enabled);
        },
        L"無法儲存 GPU Boost 設定，請稍後再試。");
    bind_setting_toggle(
        named<ToggleSwitch>(shell_, L"FullWidthToggle"), named<TextBlock>(shell_, L"FullWidthNote"),
        configuration_.shift_space_width_toggle_enabled,
        [this](bool enabled) {
            return configuration_.actions.save_width_toggle &&
                   configuration_.actions.save_width_toggle(enabled);
        },
        L"無法儲存全形設定，請稍後再試。");
    bind_setting_toggle(
        named<ToggleSwitch>(shell_, L"ImmediateConversionToggle"),
        named<TextBlock>(shell_, L"ImmediateConversionNote"),
        configuration_.immediate_conversion_enabled,
        [this](bool enabled) {
            return configuration_.actions.save_immediate_conversion &&
                   configuration_.actions.save_immediate_conversion(enabled);
        },
        L"無法儲存轉換顯示設定，請稍後再試。");
    bind_setting_toggle(
        named<ToggleSwitch>(shell_, L"PronounVariantPreferenceToggle"),
        named<TextBlock>(shell_, L"PronounVariantPreferenceNote"),
        configuration_.prefer_non_pronoun_variants,
        [this](bool enabled) {
            return configuration_.actions.save_pronoun_variant_preference &&
                   configuration_.actions.save_pronoun_variant_preference(enabled);
        },
        L"無法儲存代名詞預測設定，請稍後再試。");
    bind_short_term_memory();
    bind_taskbar_icon_color(
        named<ComboBox>(shell_, L"TaskbarIconColor"), named<TextBlock>(shell_, L"TaskbarIconColorNote"),
        configuration_.taskbar_icon_color,
        [this](TaskbarIconColor color) {
            return configuration_.actions.save_taskbar_icon_color &&
                   configuration_.actions.save_taskbar_icon_color(color);
        });

    custom_names_panel_ = named<StackPanel>(shell_, L"CustomNamesPanel");
    add_custom_name_button_ = named<Button>(shell_, L"AddCustomNameButton");
    add_custom_name_button_.Click([this](const auto&, const auto&) { add_custom_name_row(); });
    save_custom_names_button_ = named<Button>(shell_, L"SaveCustomNamesButton");
    save_custom_names_button_.Click([this](const auto&, const auto&) { save_custom_names(); });
    custom_names_note_ = named<TextBlock>(shell_, L"CustomNamesNote");
    saved_custom_names_.clear();
    saved_custom_names_.reserve(configuration_.custom_names.size());
    for (const auto& custom_name : configuration_.custom_names) {
        saved_custom_names_.push_back(CustomNameEntry{
            .name = custom_name.name, .readings = custom_name.readings,
        });
    }
    if (configuration_.custom_names.empty()) {
        add_custom_name_row();
    } else {
        for (const auto& custom_name : configuration_.custom_names) {
            add_custom_name_row(custom_name.name, custom_name.readings);
        }
    }

    pending_summary_ = named<TextBlock>(shell_, L"PendingSummary");
    lora_note_ = named<TextBlock>(shell_, L"LoraNote");
    encrypted_recording_ = named<ToggleSwitch>(shell_, L"EncryptedRecording");
    pending_count_ = configuration_.training_items.size();
    refresh_protection_controls();
    encrypted_recording_.Toggled([this](const auto&, const auto&) {
        if (updating_protection_) return;
        const auto& protection = configuration_.actions.protection;
        if (!encrypted_recording_.IsOn()) {
            if (protection.set_enabled) protection.set_enabled(false);
            refresh_protection_controls();
            return;
        }
        const auto status = protection.status ? protection.status() : std::nullopt;
        if (!status) {
            refresh_protection_controls();
            return;
        }
        if (!status->configured) {
            refresh_protection_controls();
            show_password_dialog(true, {});
        } else {
            if (protection.set_enabled) protection.set_enabled(true);
            refresh_protection_controls();
        }
    });
    named<Button>(shell_, L"LoraButton").Click(
        [this](const auto&, const auto&) {
            const auto report_error = [this] {
                lora_note_.Text(L"無法開啟訓練設定，請稍後再試。");
                lora_note_.Visibility(Visibility::Visible);
                if (lora_dialog_timer_) lora_dialog_timer_.Stop();
                lora_dialog_timer_ = nullptr;
            };
            try {
                show_lora_training_dialog();
                lora_note_.Visibility(Visibility::Collapsed);
            } catch (const winrt::hresult_error& error) {
                OutputDebugStringW((L"[settings-ui] unable to open LoRA dialog: " +
                                    std::wstring(error.message()) + L"\n").c_str());
                report_error();
            } catch (const std::exception& error) {
                OutputDebugStringW((L"[settings-ui] unable to open LoRA dialog: " +
                                    std::wstring(winrt::to_hstring(error.what())) + L"\n").c_str());
                report_error();
            } catch (...) {
                OutputDebugStringW(L"[settings-ui] unable to open LoRA dialog: unknown error\n");
                report_error();
            }
        });

    named<TextBlock>(shell_, L"BuildLabel").Text(
        build_identity(UpdateChecker::installed_release_version(),
                       UpdateChecker::installed_commit()));
    bind_setting_toggle(
        named<ToggleSwitch>(shell_, L"UpdateNotificationsToggle"),
        named<TextBlock>(shell_, L"UpdateNotificationsNote"),
        configuration_.major_update_notifications_enabled,
        [this](bool enabled) {
            if (!configuration_.actions.save_update_notifications ||
                !configuration_.actions.save_update_notifications(enabled)) {
                return false;
            }
            configuration_.major_update_notifications_enabled = enabled;
            return true;
        },
        L"無法儲存更新通知設定，請再試一次。");
    update_button_ = named<Button>(shell_, L"UpdateButton");
    update_button_.Click([this](const auto&, const auto&) { begin_update_check(); });
    update_status_ = named<TextBlock>(shell_, L"UpdateStatus");
    stable_update_.status = named<TextBlock>(shell_, L"StableUpdateStatus");
    stable_update_.install = named<Button>(shell_, L"StableUpdateInstall");
    stable_update_.install.Click([this](const auto&, const auto&) {
        begin_update_install(ReleaseChannel::stable);
    });
    rolling_update_.status = named<TextBlock>(shell_, L"RollingUpdateStatus");
    rolling_update_.install = named<Button>(shell_, L"RollingUpdateInstall");
    rolling_update_.install.Click([this](const auto&, const auto&) {
        begin_update_install(ReleaseChannel::rolling);
    });
    for (const std::wstring name : {L"GpuBoostToggle", L"FullWidthToggle",
                                    L"ImmediateConversionToggle", L"PronounVariantPreferenceToggle",
                                    L"ShortTermMemoryToggle",
                                    L"EncryptedRecording",
                                    L"UpdateNotificationsToggle"}) {
        bind_toggle_state(named<ToggleSwitch>(shell_, name.c_str()),
                          named<TextBlock>(shell_, (name + L"State").c_str()));
    }
    xaml_source_.Content(shell_);
}

void SettingsWindow::bind_short_term_memory() {
    short_term_memory_ = named<ToggleSwitch>(shell_, L"ShortTermMemoryToggle");
    const auto note = named<TextBlock>(shell_, L"ShortTermMemoryNote");
    short_term_memory_.Toggled([this, note](const auto&, const auto&) {
        if (!short_term_memory_.IsEnabled()) return;
        const bool enabled = short_term_memory_.IsOn();
        if (enabled == configuration_.short_term_memory_enabled) return;
        if (configuration_.actions.save_short_term_memory &&
            configuration_.actions.save_short_term_memory(enabled)) {
            configuration_.short_term_memory_enabled = enabled;
            note.Visibility(Visibility::Collapsed);
            return;
        }
        short_term_memory_.IsOn(configuration_.short_term_memory_enabled);
        note.Text(L"無法儲存短期記憶設定，請稍後再試。");
        note.Visibility(Visibility::Visible);
    });
    refresh_short_term_memory();
}

void SettingsWindow::refresh_short_term_memory() {
    if (!short_term_memory_) return;
    const bool supported = configuration_.actions.short_term_memory_supported &&
                           configuration_.actions.short_term_memory_supported();
    short_term_memory_.IsEnabled(false);
    short_term_memory_.IsOn(supported && configuration_.short_term_memory_enabled);
    short_term_memory_.IsEnabled(supported);
}

void SettingsWindow::refresh_protection_controls() {
    if (!encrypted_recording_) return;
    const auto& protection = configuration_.actions.protection;
    const auto result = protection.status ? protection.status() : std::nullopt;
    const bool ok = result.has_value();
    const auto status = result.value_or(ProtectionStatus{});
    updating_protection_ = true;
    encrypted_recording_.IsOn(ok && status.enabled);
    encrypted_recording_.IsEnabled(ok);
    named<TextBlock>(shell_, L"PasswordStatus")
        .Text(!ok ? L"無法讀取密碼狀態" : (status.configured ? L"密碼已設定" : L"密碼未設定"));
    updating_protection_ = false;
    refresh_pending_summary();
}

winrt::Windows::Foundation::IAsyncOperation<bool> SettingsWindow::run_in_background(
    std::function<bool()> work) {
    const auto operations = background_operations_;
    const auto dispatcher = shell_.DispatcherQueue();
    operations->fetch_add(1, std::memory_order_acq_rel);
    bool result = false;
    try {
        co_await winrt::resume_background();
        result = work();
    } catch (...) {}
    operations->fetch_sub(1, std::memory_order_acq_rel);
    operations->notify_all();
    // Complete on the dispatcher, outside a synchronous COM continuation.
    if (!co_await ResumeOnDispatcher{dispatcher}) co_return false;
    co_return result;
}

void SettingsWindow::show_password_dialog(bool setup, PasswordAction action,
                                         bool clean_datasets,
                                         std::function<void()> on_success) {
    if (password_dialog_open_) {
        if (password_dialog_closing_) {
            reopen_password_dialog_ = [this, setup, action = std::move(action), clean_datasets,
                                          on_success = std::move(on_success)]() mutable {
                show_password_dialog(
                    setup, std::move(action), clean_datasets, std::move(on_success));
            };
        }
        return;
    }
    ContentDialog dialog;
    dialog.XamlRoot(shell_.XamlRoot());
    dialog.RequestedTheme(shell_.ActualTheme());
    dialog.Title(winrt::box_value(setup ? L"設定密碼" : L"輸入密碼以繼續"));
    dialog.PrimaryButtonText(setup ? L"設定並開啟" : L"繼續");
    dialog.CloseButtonText(L"取消");
    StackPanel content;
    content.Spacing(12);
    content.Width(400);
    auto description = make_text(setup
        ? L"設定密碼以保護對話資料，如果不知道要設什麼建議 0000。"
        : L"請輸入密碼以解密對話資料。", body_text_size);
    description.TextWrapping(TextWrapping::Wrap);
    content.Children().Append(description);
    auto note = make_text(L"密碼不會被系統保存，忘記將無法還原。", caption_text_size);
    note.TextWrapping(TextWrapping::Wrap);
    note.Visibility(setup ? Visibility::Visible : Visibility::Collapsed);
    content.Children().Append(note);
    PasswordBox password;
    Automation::AutomationProperties::SetAutomationId(password, L"PasswordInput");
    password.PlaceholderText(L"密碼");
    content.Children().Append(password);
    PasswordBox confirmation;
    confirmation.PlaceholderText(L"再次輸入密碼");
    confirmation.Visibility(setup ? Visibility::Visible : Visibility::Collapsed);
    content.Children().Append(confirmation);
    struct PasswordDialogState {
        bool setup;
        bool confirming_reset = false;
        bool input_enabled = true;
        bool busy = false;
        bool succeeded = false;
        winrt::hstring previous_status;
    };
    auto dialog_state = std::make_shared<PasswordDialogState>(PasswordDialogState{setup});
    Button reset;
    reset.Content(winrt::box_value(L"忘記密碼，清除所有對話資料"));
    reset.HorizontalAlignment(HorizontalAlignment::Right);
    reset.Visibility(setup ? Visibility::Collapsed : Visibility::Visible);
    TextBlock status;
    status.TextWrapping(TextWrapping::Wrap);
    content.Children().Append(status);
    content.Children().Append(reset);
    reset.Click([weak_dialog = winrt::make_weak(dialog), dialog_state, password,
                 confirmation, description, note, status](const auto& sender, const auto&) {
        const auto dialog = weak_dialog.get();
        if (!dialog) return;
        dialog_state->confirming_reset = true;
        dialog_state->input_enabled = dialog.IsPrimaryButtonEnabled();
        dialog_state->previous_status = status.Text();
        dialog.Title(winrt::box_value(L"清除所有對話資料？"));
        dialog.PrimaryButtonText(L"確認清除");
        dialog.CloseButtonText(L"返回");
        dialog.IsPrimaryButtonEnabled(true);
        description.Text(L"所有對話記錄及訓練暫存資料將永久刪除，無法復原。LoRA 模型檔及訓練歷程會保留。清除後可重新設定密碼。");
        password.Password(L"");
        confirmation.Password(L"");
        password.Visibility(Visibility::Collapsed);
        confirmation.Visibility(Visibility::Collapsed);
        note.Visibility(Visibility::Collapsed);
        sender.as<Button>().Visibility(Visibility::Collapsed);
        status.Text(L"");
    });
    dialog.CloseButtonClick([dialog_state, password, confirmation, description, note, reset, status](
        const auto& sender, const ContentDialogButtonClickEventArgs& args) {
        if (!dialog_state->confirming_reset) return;
        args.Cancel(true);
        dialog_state->confirming_reset = false;
        const auto dialog = sender.as<ContentDialog>();
        dialog.Title(winrt::box_value(dialog_state->setup ? L"設定密碼" : L"輸入密碼以繼續"));
        dialog.PrimaryButtonText(dialog_state->setup ? L"設定並開啟" : L"繼續");
        dialog.CloseButtonText(L"取消");
        dialog.IsPrimaryButtonEnabled(dialog_state->input_enabled);
        description.Text(dialog_state->setup
            ? L"設定密碼以保護對話資料，如果不知道要設什麼建議 0000。"
            : L"請輸入密碼以解密對話資料。");
        password.Visibility(Visibility::Visible);
        confirmation.Visibility(dialog_state->setup ? Visibility::Visible : Visibility::Collapsed);
        note.Visibility(dialog_state->setup ? Visibility::Visible : Visibility::Collapsed);
        reset.Visibility(dialog_state->setup ? Visibility::Collapsed : Visibility::Visible);
        status.Text(dialog_state->previous_status);
        password.Focus(FocusState::Programmatic);
    });
    dialog.Content(content);
    dialog.Opened([this, setup, clean_datasets, status, password](const auto& sender, const auto&) {
        password.Focus(FocusState::Programmatic);
        if (!setup && !clean_datasets) return;
        const auto& protection = configuration_.actions.protection;
        const auto result = protection.cleanup ? protection.cleanup() : std::nullopt;
        const auto removed = result.value_or(0);
        if (!result) {
            status.Text(L"無法清除明文暫存檔，目前不能繼續。請結束訓練並確認檔案權限後重試。");
            sender.as<ContentDialog>().IsPrimaryButtonEnabled(false);
        } else if (removed != 0) {
            status.Text(L"偵測到明文暫存檔，已刪除 " + std::to_wstring(removed) +
                        L" 個檔案；這些暫存資料不會再用於訓練。");
        }
    });
    dialog.PrimaryButtonClick([this, dialog_state, password, confirmation, description, note, reset, status, action = std::move(action)](
        const auto& sender, const ContentDialogButtonClickEventArgs& args) {
        if (dialog_state->confirming_reset) {
            args.Cancel(true);
            const auto dialog = sender.as<ContentDialog>();
            const auto& protection = configuration_.actions.protection;
            if (!protection.reset || !protection.reset()) {
                status.Text(L"清除未完成，請先結束訓練並確認檔案權限後重試。LoRA 模型檔不會被刪除。");
                return;
            }
            if (const auto close = close_lora_dialog_) close();
            configuration_.training_items.clear();
            set_pending_count(0);
            refresh_protection_controls();
            password.Password(L"");
            confirmation.Password(L"");
            confirmation.Visibility(Visibility::Visible);
            dialog_state->setup = true;
            dialog_state->confirming_reset = false;
            dialog.Title(winrt::box_value(L"設定密碼"));
            dialog.PrimaryButtonText(L"設定並開啟");
            dialog.IsPrimaryButtonEnabled(true);
            dialog.CloseButtonText(L"取消");
            password.Visibility(Visibility::Visible);
            note.Visibility(Visibility::Visible);
            reset.Visibility(Visibility::Collapsed);
            description.Text(L"設定密碼以保護對話資料，如果不知道要設什麼建議 0000。");
            reset.Content(winrt::box_value(L"忘記密碼，清除所有對話資料"));
            status.Text(L"已清除所有對話資料，LoRA 模型檔已保留。請設定新密碼。");
            password.Focus(FocusState::Programmatic);
            return;
        }
        if (dialog_state->busy) {
            args.Cancel(true);
            return;
        }
        auto secret = to_utf16(password.Password());
        auto repeated = to_utf16(confirmation.Password());
        const bool valid = !secret.empty() && (!dialog_state->setup || secret == repeated);
        if (!repeated.empty()) SecureZeroMemory(repeated.data(), repeated.size() * sizeof(char16_t));
        password.Password(L"");
        confirmation.Password(L"");
        PasswordAction operation =
            dialog_state->setup
                ? PasswordAction{[this](std::u16string_view value)
                                     -> winrt::Windows::Foundation::IAsyncOperation<bool> {
                      const auto setup_password = configuration_.actions.protection.setup;
                      const auto alive = restore_ui_alive_;
                      const bool ok = co_await run_in_background([setup_password, value] {
                          return setup_password && setup_password(value);
                      });
                      if (alive->load(std::memory_order_acquire)) refresh_protection_controls();
                      co_return ok;
                  }}
                : action;
        if (!valid || !operation) {
            if (!secret.empty()) SecureZeroMemory(secret.data(), secret.size() * sizeof(char16_t));
            args.Cancel(true);
            status.Text(L"請輸入密碼，並確認兩次輸入相同。");
            return;
        }
        // Keep the dialog open without holding a button deferral across the
        // background operation. A pending deferral also blocks the Close button.
        args.Cancel(true);
        [](ContentDialog dialog,
           std::shared_ptr<PasswordDialogState> dialog_state, PasswordAction operation,
           std::u16string secret, PasswordBox password, Button reset, TextBlock status,
           std::shared_ptr<std::atomic_bool> alive) -> winrt::fire_and_forget {
            const auto dispatcher = dialog.DispatcherQueue();
            dialog_state->busy = true;
            dialog.IsPrimaryButtonEnabled(false);
            password.IsEnabled(false);
            reset.IsEnabled(false);
            status.Text(dialog_state->setup ? L"正在設定密碼…" : L"正在解密對話資料…");
            bool ok = false;
            try {
                ok = co_await operation(secret);
            } catch (...) {}
            SecureZeroMemory(secret.data(), secret.size() * sizeof(char16_t));
            if (!co_await ResumeOnDispatcher{dispatcher}) co_return;
            dialog_state->busy = false;
            try {
                if (alive->load(std::memory_order_acquire)) {
                    dialog.IsPrimaryButtonEnabled(true);
                    password.IsEnabled(true);
                    reset.IsEnabled(true);
                    status.Text(L"");
                    if (ok) {
                        dialog_state->succeeded = true;
                        dialog.Hide();
                    } else {
                        status.Text(L"密碼錯誤或資料處理失敗，請重試。");
                        password.Focus(FocusState::Programmatic);
                    }
                }
            } catch (...) {
                OutputDebugStringW(L"[settings-ui] unable to finish password operation\n");
            }
        }(sender.as<ContentDialog>(), dialog_state, std::move(operation),
          std::move(secret), password, reset, status, restore_ui_alive_);
    });
    dialog.Closing([this, dialog_state, alive = restore_ui_alive_](
                       const auto&, const ContentDialogClosingEventArgs& args) {
        if (dialog_state->busy) {
            args.Cancel(true);
        } else if (alive->load(std::memory_order_acquire)) {
            password_dialog_closing_ = true;
        }
    });
    dialog.Closed([this, alive = restore_ui_alive_](const auto&, const auto&) {
        if (!alive->load(std::memory_order_acquire)) return;
        password_dialog_open_ = false;
        password_dialog_closing_ = false;
        if (auto reopen = std::exchange(reopen_password_dialog_, {})) {
            shell_.DispatcherQueue().TryEnqueue([alive, reopen = std::move(reopen)] {
                if (alive->load(std::memory_order_acquire)) reopen();
            });
        }
    });
    password_dialog_open_ = true;
    [](SettingsWindow* self, ContentDialog dialog,
       std::shared_ptr<PasswordDialogState> dialog_state, PasswordBox password,
       PasswordBox confirmation, std::function<void()> on_success,
       std::shared_ptr<std::atomic_bool> alive) -> winrt::fire_and_forget {
        const auto dispatcher = dialog.DispatcherQueue();
        bool closed = false;
        try {
            co_await dialog.ShowAsync();
            closed = true;
        } catch (const winrt::hresult_error& error) {
            OutputDebugStringW((L"[settings-ui] unable to show password dialog: " +
                                std::wstring(error.message()) + L"\n").c_str());
        } catch (...) {
            OutputDebugStringW(L"[settings-ui] unable to show password dialog\n");
        }
        if (!co_await ResumeOnDispatcher{dispatcher}) co_return;
        if (!alive->load(std::memory_order_acquire)) co_return;
        if (!closed) self->password_dialog_open_ = false;
        password.Password(L"");
        confirmation.Password(L"");
        if (closed && dialog_state->succeeded && on_success) {
            try {
                on_success();
            } catch (...) {
                OutputDebugStringW(L"[settings-ui] password success action failed\n");
            }
        }
    }(this, dialog, dialog_state, password, confirmation, std::move(on_success),
      restore_ui_alive_);
}

bool SettingsWindow::load_training_items(std::u16string_view password, std::int64_t base_run_id) {
    configuration_.training_items.clear();
    auto items =
        fetch_training_items(configuration_.actions.load_training_items, password, base_run_id);
    if (!items) return false;
    configuration_.training_items = std::move(*items);
    return true;
}

void SettingsWindow::show_lora_training_dialog() {
    if (lora_dialog_open_) return;
    const auto dialog_current_base = current_lora_base(configuration_);
    const auto dialog_generation = load_lora_history_generation(
        configuration_, dialog_current_base, LoraModelGeneration::current);
    const auto& history = dialog_generation.runs;
    const auto& catalog = dialog_generation.catalog;
    const auto applied_base_id = applied_history_id(history,
        configuration_.model_path, configuration_.base_model_path,
        dialog_current_base, catalog);
    const auto dialog_bases = lora_history_bases(history, dialog_current_base, catalog);
    const std::int64_t initial_base_id = applied_base_id == 0 &&
            dialog_current_base && !dialog_bases.empty()
        ? dialog_bases.front().id : applied_base_id != -1 ? applied_base_id
        : (!dialog_bases.empty() ? dialog_bases.front().id :
           (history.empty() ? 0 : history.back().id));
    if (!load_training_items({}, initial_base_id < 0 ? 0 : initial_base_id)) {
        throw std::runtime_error("unable to load training metadata");
    }

    struct DialogState {
        Grid overlay{nullptr};
        ContentControl content{nullptr};
        TextBlock title{nullptr};
        Button primary_button{nullptr};
        Button secondary_button{nullptr};
        std::vector<TrainingDataOption> items;
        std::vector<bool> deleted_items;
        std::size_t active_count = 0;
        std::size_t current_page = 0;
        ListView training_items{nullptr};
        TextBlock training_summary{nullptr};
        TextBlock delete_status{nullptr};
        TextBlock page_summary{nullptr};
        Button previous_page{nullptr};
        Button next_page{nullptr};
        ToggleSwitch only_manually_selected{nullptr};
        Button training_data_button{nullptr};
        Button export_training_data_button{nullptr};
        TextBlock export_training_data_status{nullptr};
        Button training_base_button{nullptr};
        TextBlock training_base_summary{nullptr};
        ComboBox training_base{nullptr};
        std::vector<LoraHistoryRunView> history;
        std::optional<LoraHistoryBaseView> current_base;
        std::vector<LoraHistoryBaseView> catalog;
        std::string observed_base_fingerprint;
        std::string observed_base_revision;
        std::vector<std::int64_t> base_run_ids;
        std::vector<std::string> base_fingerprints;
        std::vector<std::string> base_revisions;
        struct BaseParameters {
            std::int32_t rank = 0;
            double alpha = 0;
            double dropout = 0;
            std::u16string target_modules;
        };
        std::vector<BaseParameters> base_parameters;
        StackPanel training_data_page{nullptr};
        ScrollViewer main_page{nullptr};
        bool selecting_training_data = false;
        ComboBox training_strength{nullptr};
        TextBlock strength_description{nullptr};
        ToggleSwitch only_selected_sentences{nullptr};
        ToggleSwitch train_until_remembered{nullptr};
        ToggleSwitch only_train_incorrect{nullptr};
        ToggleSwitch use_candidate_loss{nullptr};
        ToggleSwitch stabilize_intruders{nullptr};
        StackPanel advanced_settings{nullptr};
        TextBox rank{nullptr};
        TextBox alpha{nullptr};
        TextBox dropout{nullptr};
        TextBox batch_size{nullptr};
        TextBox gradient_accumulation{nullptr};
        TextBox epochs{nullptr};
        TextBox max_steps{nullptr};
        TextBox learning_rate{nullptr};
        TextBox weight_decay{nullptr};
        TextBox warmup_steps{nullptr};
        TextBox max_gradient_norm{nullptr};
        TextBox save_every{nullptr};
        TextBox seed{nullptr};
        TextBox max_sequence_length{nullptr};
        TextBox target_modules{nullptr};
        ComboBox device{nullptr};
        ComboBox dtype{nullptr};
        ToggleSwitch shuffle{nullptr};
        ProgressBar progress{nullptr};
        ProgressBar download_progress{nullptr};
        TextBlock status{nullptr};
        Grid model_icons{nullptr};
        TextBlock model_status_detail{nullptr};
        Button download_model{nullptr};
        Button cancel{nullptr};
        Grid trainer_icons{nullptr};
        TextBlock trainer_status_detail{nullptr};
        TextBlock trainer_warning{nullptr};
        Button install_trainer{nullptr};
        Button cancel_trainer{nullptr};
        ProgressBar trainer_progress{nullptr};
        Grid cuda_runtime_icons{nullptr};
        TextBlock cuda_runtime_status{nullptr};
        Button check_updates{nullptr};
        Button install_cuda_runtime{nullptr};
        Button remove_cuda_runtime{nullptr};
        Button reload_model{nullptr};
        TextBlock estimated_steps{nullptr};
        DispatcherTimer timer{nullptr};
        std::u16string output_model_path;
        bool training_observed = false;
        bool model_applied = false;
        bool model_available = false;
        TrainerInstallState trainer_state = TrainerInstallState::missing;
        Expander setup_expander{nullptr};
        TextBlock setup_summary{nullptr};
        bool setup_expansion_initialized = false;
        bool setup_user_changed = false;
        bool changing_setup_expansion = false;
        bool setup_needs_attention = false;
        CudaRuntimeState cuda_runtime = CudaRuntimeState::unknown;
        bool checking_updates_observed = false;
        bool model_checked = false;
        bool busy = false;
        bool training_busy = false;
        bool cancel_requested = false;
        bool rebuilding_base_choices = false;
        bool closed = false;
    };

    auto state = std::make_shared<DialogState>();
    state->history = history;
    state->catalog = catalog;
    state->current_base = dialog_current_base;
    if (dialog_current_base) {
        state->observed_base_fingerprint = dialog_current_base->fingerprint;
        state->observed_base_revision = dialog_current_base->revision;
    }
    state->items = std::move(configuration_.training_items);
    state->deleted_items.assign(state->items.size(), false);
    state->active_count = state->items.size();
    state->overlay = ui::load_xaml_resource(IDR_LORA_DIALOG_XAML).as<Grid>();
    const auto dialog_root = state->overlay.as<FrameworkElement>();
    state->content = named<ContentControl>(dialog_root, L"DialogContent");
    state->title = named<TextBlock>(dialog_root, L"DialogTitle");
    state->primary_button = named<Button>(dialog_root, L"DialogPrimaryButton");
    state->secondary_button = named<Button>(dialog_root, L"DialogSecondaryButton");
    state->main_page = named<ScrollViewer>(dialog_root, L"MainScroll");
    state->setup_expander = named<Expander>(dialog_root, L"SetupExpander");
    state->setup_summary = named<TextBlock>(dialog_root, L"SetupSummary");
    const auto weak_dialog = std::weak_ptr<DialogState>(state);
    state->setup_expander.Expanding([weak_dialog](const auto&, const auto&) {
        if (const auto current = weak_dialog.lock(); current &&
            current->setup_expansion_initialized &&
            !current->changing_setup_expansion)
            current->setup_user_changed = true;
    });
    state->setup_expander.Collapsed([weak_dialog](const auto&, const auto&) {
        if (const auto current = weak_dialog.lock(); current &&
            current->setup_expansion_initialized &&
            !current->changing_setup_expansion)
            current->setup_user_changed = true;
    });
    state->model_icons = named<Grid>(dialog_root, L"ModelIcons");
    state->model_status_detail = named<TextBlock>(dialog_root, L"ModelStatusDetail");
    state->download_progress = named<ProgressBar>(dialog_root, L"DownloadProgress");
    state->download_model = named<Button>(dialog_root, L"DownloadModelButton");
    state->cancel = named<Button>(dialog_root, L"CancelModelButton");
    state->trainer_icons = named<Grid>(dialog_root, L"TrainerIcons");
    state->trainer_status_detail = named<TextBlock>(dialog_root, L"TrainerStatusDetail");
    state->trainer_warning = named<TextBlock>(dialog_root, L"TrainerWarning");
    state->install_trainer = named<Button>(dialog_root, L"InstallTrainerButton");
    state->cancel_trainer = named<Button>(dialog_root, L"CancelTrainerButton");
    state->trainer_progress = named<ProgressBar>(dialog_root, L"TrainerProgress");
    state->cuda_runtime_icons = named<Grid>(dialog_root, L"CudaRuntimeIcons");
    state->cuda_runtime_status = named<TextBlock>(dialog_root, L"CudaRuntimeStatus");
    state->check_updates = named<Button>(dialog_root, L"CheckUpdatesButton");
    state->install_cuda_runtime = named<Button>(dialog_root, L"InstallCudaRuntimeButton");
    state->remove_cuda_runtime = named<Button>(dialog_root, L"RemoveCudaRuntimeButton");
    state->training_summary = named<TextBlock>(dialog_root, L"TrainingSummary");
    state->training_data_button = named<Button>(dialog_root, L"TrainingDataButton");
    state->export_training_data_button = named<Button>(dialog_root, L"ExportTrainingDataButton");
    state->export_training_data_status = named<TextBlock>(dialog_root, L"ExportTrainingDataStatus");
    state->export_training_data_button.IsEnabled(
        static_cast<bool>(configuration_.actions.export_training_data));
    state->export_training_data_button.Click([this, state](const auto&, const auto&) {
        state->export_training_data_status.Visibility(Visibility::Visible);
        const auto& protection = configuration_.actions.protection;
        const auto status = protection.status ? protection.status() : std::nullopt;
        if (!status || !status->configured) {
            state->export_training_data_status.Text(L"請先在設定頁設定對話資料密碼，再匯出訓練資料。");
            return;
        }
        try {
            const auto destination = training_export_destination(window_);
            if (!destination) {
                state->export_training_data_status.Text(L"已取消匯出。");
                return;
            }
            show_password_dialog(false,
                [this, state, destination = *destination](std::u16string_view password)
                    -> winrt::Windows::Foundation::IAsyncOperation<bool> {
                    if (state->closed) co_return false;
                    const auto callback = configuration_.actions.export_training_data;
                    const auto alive = restore_ui_alive_;
                    state->export_training_data_button.IsEnabled(false);
                    state->export_training_data_status.Text(L"正在匯出訓練資料…");
                    const bool ok = co_await run_in_background([callback, password, destination] {
                        return callback && callback(password, destination);
                    });
                    if (alive->load(std::memory_order_acquire) && !state->closed) {
                        state->export_training_data_button.IsEnabled(static_cast<bool>(callback));
                        state->export_training_data_status.Text(ok
                            ? L"已匯出至：" + destination.wstring()
                            : L"匯出失敗，請確認密碼與儲存位置後重試。");
                    }
                    co_return ok;
                }, false);
        } catch (...) {
            state->export_training_data_status.Text(L"無法開啟儲存視窗，請稍後重試。");
        }
    });
    state->training_base_button = named<Button>(dialog_root, L"TrainingBaseButton");
    state->training_base_summary = named<TextBlock>(dialog_root, L"TrainingBaseSummary");
    state->training_base = named<ComboBox>(dialog_root, L"TrainingBase");
    if (!state->current_base) {
        state->base_run_ids.push_back(0);
        state->base_fingerprints.emplace_back();
        state->base_revisions.emplace_back();
        state->base_parameters.emplace_back();
        ComboBoxItem base;
        base.Content(winrt::box_value(L"Base model"));
        state->training_base.Items().Append(base);
    }
    for (const auto& base_model : lora_history_bases(
            history, state->current_base, state->catalog)) {
        if (base_model.fingerprint.empty()) continue;
        state->base_run_ids.push_back(base_model.id);
        state->base_fingerprints.push_back(base_model.fingerprint);
        state->base_revisions.push_back(base_model.revision);
        state->base_parameters.emplace_back();
        ComboBoxItem base;
        base.Content(winrt::box_value(L"Base model " +
            std::wstring(base_model.fingerprint.begin(),
                         base_model.fingerprint.begin() +
                         std::min<std::size_t>(8, base_model.fingerprint.size()))));
        state->training_base.Items().Append(base);
    }
    for (const auto& run : history) {
        state->base_run_ids.push_back(run.id);
        state->base_fingerprints.emplace_back();
        state->base_revisions.emplace_back();
        state->base_parameters.push_back(DialogState::BaseParameters{
            .rank = run.rank,
            .alpha = run.alpha,
            .dropout = run.dropout,
            .target_modules = run.target_modules,
        });
        ComboBoxItem choice;
        choice.Content(winrt::box_value(std::format(
            L"#{}  {}", run.id, run.completed_local)));
        state->training_base.Items().Append(choice);
    }
    const auto initial_base = std::ranges::find(
        state->base_run_ids, initial_base_id);
    state->training_base.SelectedIndex(initial_base == state->base_run_ids.end()
        ? 0 : static_cast<std::int32_t>(initial_base - state->base_run_ids.begin()));

    state->training_base_button.Click([this, weak_dialog](const auto&, const auto&) {
        const auto state = weak_dialog.lock();
        if (!state || state->closed) return;
        const auto index = state->training_base.SelectedIndex();
        const auto selected = index >= 0
            ? state->base_run_ids[static_cast<std::size_t>(index)] : 0;
        show_history_picker(state->training_base_button, state->history,
            selected, applied_history_id(state->history, configuration_.model_path,
                configuration_.base_model_path, state->current_base, state->catalog),
            LoraHistoryTreeAction::choose_training_base,
            state->current_base,
            state->catalog,
            [weak_state = std::weak_ptr<DialogState>(state)](std::int64_t id) {
                const auto dialog = weak_state.lock();
                if (!dialog || dialog->closed) return;
                const auto found = std::ranges::find(dialog->base_run_ids, id);
                if (found == dialog->base_run_ids.end()) return;
                dialog->training_base.SelectedIndex(
                    static_cast<std::int32_t>(found - dialog->base_run_ids.begin()));
            });
    });
    const auto refresh_training_count =
        std::make_shared<std::function<void()>>();
    if (state->items.empty()) {
        named<TextBlock>(dialog_root, L"EmptyTrainingItems").Visibility(Visibility::Visible);
        state->training_data_button.IsEnabled(false);
    }
    {
        state->training_data_page =
            ui::load_xaml_resource(IDR_LORA_SELECTION_XAML).as<StackPanel>();
        state->training_items =
            named<ListView>(state->training_data_page, L"TrainingItems");
        const bool dark_selection = system_uses_dark_theme();
        named<Border>(state->training_data_page, L"TrainingItemsBorder").BorderBrush(
            dark_selection ? solid_brush(64, 64, 64) : solid_brush(225, 225, 225));
        state->training_items.Resources().Insert(
            winrt::box_value(L"ListViewItemBackground"),
            dark_selection ? solid_brush(39, 39, 39) : solid_brush(243, 244, 246));
        state->page_summary = named<TextBlock>(state->training_data_page, L"PageSummary");
        state->delete_status = named<TextBlock>(
            state->training_data_page, L"DeleteStatus");
        state->previous_page =
            named<Button>(state->training_data_page, L"PreviousPageButton");
        state->next_page = named<Button>(state->training_data_page, L"NextPageButton");
        state->only_manually_selected =
            named<ToggleSwitch>(state->training_data_page, L"OnlyManuallySelected");

        const auto visible_training_item_indices = [state] {
            std::vector<std::size_t> indices;
            indices.reserve(state->items.size());
            for (std::size_t index = 0; index < state->items.size(); ++index) {
                if (!state->only_manually_selected.IsOn() || state->items[index].revice) {
                    indices.push_back(index);
                }
            }
            return indices;
        };

        const auto render_page = std::make_shared<std::function<void()>>();
        *render_page = [this, state, dark_selection, refresh_training_count,
                        visible_training_item_indices] {
            state->training_items.Items().Clear();
            const auto visible_indices = visible_training_item_indices();
            const std::size_t page_count =
                (visible_indices.size() + training_page_size - 1) /
                training_page_size;
            if (page_count != 0 && state->current_page >= page_count) {
                state->current_page = page_count - 1;
            }
            const std::size_t begin = state->current_page * training_page_size;
            const std::size_t end = std::min(
                begin + training_page_size, visible_indices.size());
            for (std::size_t position = begin; position < end; ++position) {
                const std::size_t index = visible_indices[position];
                const auto& item = state->items[index];
                Grid row;
                ColumnDefinition action_column;
                action_column.Width(GridLength{44, GridUnitType::Pixel});
                row.ColumnDefinitions().Append(action_column);
                row.ColumnDefinitions().Append(ColumnDefinition{});
                Button remove;
                remove.Width(32);
                remove.Height(32);
                remove.Padding(Thickness{0});
                remove.VerticalAlignment(VerticalAlignment::Center);
                FontIcon icon;
                icon.FontFamily(FontFamily(L"Segoe Fluent Icons"));
                icon.Glyph(L"\uE74D");
                icon.FontSize(16);
                remove.Content(icon);
                Automation::AutomationProperties::SetName(
                    remove, L"刪除訓練資料");
                ToolTipService::SetToolTip(remove, winrt::box_value(L"刪除訓練資料"));
                Grid::SetColumn(remove, 0);
                row.Children().Append(remove);
                FrameworkElement content{nullptr};
                try {
                    auto root = ui::load_xaml_resource(
                        IDR_LORA_TRAINING_ITEM_XAML).as<Grid>();
                    render_training_item(item, root, root, dark_selection);
                    Automation::AutomationProperties::SetName(
                        root, to_hstring(item.answer));
                    content = root;
                } catch (...) {
                    TextBlock fallback;
                    fallback.Text(to_hstring(item.answer));
                    fallback.FontSize(18);
                    fallback.Padding(Thickness{12, 10, 12, 10});
                    fallback.TextWrapping(TextWrapping::WrapWholeWords);
                    content = fallback;
                }
                Grid::SetColumn(content, 1);
                row.Children().Append(content);
                if (state->deleted_items[index]) {
                    row.Opacity(0.4);
                    remove.IsEnabled(false);
                }
                remove.Click([this, state, index, row, remove, refresh_training_count]
                    (const auto&, const auto&) {
                    if (state->closed || state->deleted_items[index]) return;
                    const auto callback = configuration_.actions.delete_training_item;
                    const bool result = callback && callback(state->items[index].event_id);
                    if (!result) {
                        state->delete_status.Text(L"刪除失敗，請稍後再試。");
                        state->delete_status.Visibility(Visibility::Visible);
                        return;
                    }
                    state->delete_status.Visibility(Visibility::Collapsed);
                    state->deleted_items[index] = true;
                    --state->active_count;
                    row.Opacity(0.4);
                    remove.IsEnabled(false);
                    (*refresh_training_count)();
                });
                state->training_items.Items().Append(row);
            }
            state->page_summary.Text(visible_indices.empty()
                ? L"沒有符合條件的資料"
                : L"第 " + std::to_wstring(state->current_page + 1) + L" / " +
                      std::to_wstring(page_count) + L" 頁（" +
                      std::to_wstring(begin + 1) + L"–" + std::to_wstring(end) +
                      L"）");
            state->previous_page.IsEnabled(state->current_page != 0);
            state->next_page.IsEnabled(state->current_page + 1 < page_count);
        };
        state->previous_page.Click(
            [state, render_page](const auto&, const auto&) {
                if (state->current_page != 0) --state->current_page;
                (*render_page)();
            });
        state->next_page.Click(
            [state, render_page, visible_training_item_indices](const auto&, const auto&) {
                const auto visible_count = visible_training_item_indices().size();
                const std::size_t page_count =
                    (visible_count + training_page_size - 1) /
                    training_page_size;
                if (state->current_page + 1 < page_count) ++state->current_page;
                (*render_page)();
            });
        state->only_manually_selected.Toggled(
            [state, render_page](const auto&, const auto&) {
                state->current_page = 0;
                (*render_page)();
            });
        (*render_page)();
        state->training_data_button.Click([this, state, render_page](const auto&, const auto&) {
            show_password_dialog(
                false,
                [this, state](std::u16string_view password)
                    -> winrt::Windows::Foundation::IAsyncOperation<bool> {
                    const auto base_index = state->training_base.SelectedIndex();
                    if (base_index < 0 || state->closed) co_return false;
                    const auto base_id = state->base_run_ids[static_cast<std::size_t>(base_index)];
                    const auto callback = configuration_.actions.load_training_items;
                    const auto alive = restore_ui_alive_;
                    std::optional<std::vector<TrainingDataOption>> decrypted;
                    co_await run_in_background([&] {
                        decrypted =
                            fetch_training_items(callback, password, base_id < 0 ? 0 : base_id);
                        return decrypted.has_value();
                    });
                    if (!decrypted || !alive->load(std::memory_order_acquire) || state->closed) {
                        co_return false;
                    }
                    state->items = std::move(*decrypted);
                    state->deleted_items.assign(state->items.size(), false);
                    state->active_count = state->items.size();
                    state->current_page = 0;
                    co_return true;
                },
                false,
                [state, render_page] {
                    if (state->closed) return;
                    (*render_page)();
                    state->selecting_training_data = true;
                    state->content.Content(state->training_data_page);
                    state->title.Text(L"檢視訓練資料");
                    state->primary_button.Content(winrt::box_value(L"完成"));
                    Grid::SetColumnSpan(state->primary_button, 2);
                    state->secondary_button.Visibility(Visibility::Collapsed);
                    state->primary_button.IsEnabled(true);
                });
        });
    }

    state->training_strength = named<ComboBox>(dialog_root, L"TrainingStrength");
    state->strength_description = named<TextBlock>(dialog_root, L"StrengthDescription");
    state->only_selected_sentences = named<ToggleSwitch>(dialog_root, L"OnlySelectedSentences");
    state->train_until_remembered = named<ToggleSwitch>(dialog_root, L"TrainUntilRemembered");
    state->only_train_incorrect = named<ToggleSwitch>(dialog_root, L"OnlyTrainIncorrect");
    state->use_candidate_loss = named<ToggleSwitch>(dialog_root, L"UseCandidateLoss");
    state->stabilize_intruders = named<ToggleSwitch>(dialog_root, L"StabilizeIntruders");
    state->advanced_settings = named<StackPanel>(dialog_root, L"AdvancedTrainingSettings");
    state->rank = named<TextBox>(dialog_root, L"Rank");
    state->alpha = named<TextBox>(dialog_root, L"Alpha");
    state->dropout = named<TextBox>(dialog_root, L"Dropout");
    state->batch_size = named<TextBox>(dialog_root, L"BatchSize");
    state->gradient_accumulation = named<TextBox>(dialog_root, L"GradientAccumulation");
    state->epochs = named<TextBox>(dialog_root, L"Epochs");
    state->max_steps = named<TextBox>(dialog_root, L"MaxSteps");
    state->learning_rate = named<TextBox>(dialog_root, L"LearningRate");
    state->weight_decay = named<TextBox>(dialog_root, L"WeightDecay");
    state->warmup_steps = named<TextBox>(dialog_root, L"WarmupSteps");
    state->max_gradient_norm = named<TextBox>(dialog_root, L"MaxGradientNorm");
    state->save_every = named<TextBox>(dialog_root, L"SaveEvery");
    state->seed = named<TextBox>(dialog_root, L"Seed");
    state->max_sequence_length = named<TextBox>(dialog_root, L"MaxSequenceLength");
    state->target_modules = named<TextBox>(dialog_root, L"TargetModules");
    state->device = named<ComboBox>(dialog_root, L"Device");
    state->device.SelectedIndex(0);
    state->dtype = named<ComboBox>(dialog_root, L"DType");
    state->dtype.SelectedIndex(0);
    state->shuffle = named<ToggleSwitch>(dialog_root, L"Shuffle");
    state->progress = named<ProgressBar>(dialog_root, L"TrainingProgress");
    state->status = named<TextBlock>(dialog_root, L"Status");
    state->reload_model = named<Button>(dialog_root, L"ReloadModelButton");
    state->estimated_steps = named<TextBlock>(dialog_root, L"EstimatedSteps");

    const auto apply_training_strength = [state] {
        const auto strength = static_cast<llavon::service::LoraTrainingStrength>(
            state->training_strength.SelectedIndex());
        const bool advanced = strength == llavon::service::LoraTrainingStrength::advanced;
        const bool supports_remember_mode =
            strength != llavon::service::LoraTrainingStrength::ultra_low &&
            state->only_selected_sentences.IsOn();
        state->train_until_remembered.IsEnabled(supports_remember_mode);
        if (!supports_remember_mode) state->train_until_remembered.IsOn(false);
        state->advanced_settings.Visibility(
            advanced ? Visibility::Visible : Visibility::Collapsed);
        state->strength_description.Text(advanced
            ? L"可自行調整訓練參數。"
            : L"訓練強度越高，個人化效果與原有選字能力的變化都可能增加。");
        if (advanced) return;

        const auto preset = llavon::service::lora_training_preset(strength);
        state->rank.Text(L"8");
        state->alpha.Text(L"16");
        state->dropout.Text(L"0");
        state->batch_size.Text(L"1");
        state->gradient_accumulation.Text(L"1");
        state->epochs.Text(std::to_wstring(preset.epochs));
        state->max_steps.Text(L"-1");
        state->learning_rate.Text(std::format(L"{:.8g}", preset.learning_rate));
        state->weight_decay.Text(L"0");
        state->warmup_steps.Text(L"0");
        state->max_gradient_norm.Text(L"1");
        state->save_every.Text(L"0");
        state->seed.Text(L"42");
        state->max_sequence_length.Text(
            std::to_wstring(llavon::service::lora_model_context_length));
        state->target_modules.Text(L"q_proj,v_proj");
        state->device.SelectedIndex(0);
        state->dtype.SelectedIndex(0);
        state->shuffle.IsOn(true);
    };
    state->training_strength.SelectionChanged(
        [apply_training_strength](const auto&, const auto&) {
            apply_training_strength();
        });
    apply_training_strength();

    const auto eligible_training_count = [weak_dialog] {
        const auto state = weak_dialog.lock();
        if (!state || state->closed) {
            return std::pair<std::size_t, std::size_t>{};
        }
        std::size_t records = 0;
        std::size_t samples = 0;
        for (std::size_t index = 0; index < state->items.size(); ++index) {
            const auto& item = state->items[index];
            if (state->deleted_items[index] ||
                (state->only_selected_sentences.IsOn() && !item.revice)) continue;
            ++records;
            samples += item.revice
                ? llavon::service::manually_selected_record_copies : 1;
        }
        return std::pair{records, samples};
    };

    const auto refresh_estimated_steps = [weak_dialog, eligible_training_count] {
        const auto state = weak_dialog.lock();
        if (!state || state->closed) return;
        const auto parse_integer = [](const TextBox& box) -> std::optional<std::int64_t> {
            try {
                const std::wstring value = box.Text().c_str();
                std::size_t consumed = 0;
                const auto parsed = std::stoll(value, &consumed);
                return consumed == value.size()
                    ? std::optional<std::int64_t>(parsed)
                    : std::nullopt;
            } catch (...) {
                return std::nullopt;
            }
        };
        const auto batch_size = parse_integer(state->batch_size);
        const auto accumulation = parse_integer(state->gradient_accumulation);
        const auto epochs = parse_integer(state->epochs);
        const auto max_steps = parse_integer(state->max_steps);
        if (!batch_size || !accumulation || !epochs || !max_steps ||
            *batch_size <= 0 || *accumulation <= 0 || *epochs <= 0 ||
            (*max_steps < -1 || *max_steps == 0)) {
            return;
        }

        const std::uint64_t selected = static_cast<std::uint64_t>(
            eligible_training_count().second);
        const std::uint64_t batch = static_cast<std::uint64_t>(*batch_size);
        const std::uint64_t gradient = static_cast<std::uint64_t>(*accumulation);
        const std::uint64_t batches = (selected + batch - 1) / batch;
        const std::uint64_t updates = (batches + gradient - 1) / gradient;
        const std::uint64_t epoch_steps =
            updates * static_cast<std::uint64_t>(*epochs);
        const std::uint64_t estimated = *max_steps > 0
            ? std::min(epoch_steps, static_cast<std::uint64_t>(*max_steps))
            : epoch_steps;
        state->estimated_steps.Text(
            state->train_until_remembered.IsOn()
                ? L"每輪約 " + std::to_wstring(updates) +
                      L" steps，會持續訓練到所有答案正確"
                : L"預估最多 " + std::to_wstring(estimated) +
                      L" steps（有效資料可能較少）");
    };

    const auto refresh_training_selection = [this, weak_dialog,
                                             refresh_estimated_steps,
                                             eligible_training_count] {
        const auto state = weak_dialog.lock();
        if (!state || state->closed) return;
        const auto eligible = eligible_training_count().first;
        state->training_summary.Text(state->only_selected_sentences.IsOn()
            ? L"符合條件 " + std::to_wstring(eligible) + L" / 共 " +
                  std::to_wstring(state->active_count) + L" 筆"
            : training_count_label(state->active_count));
        state->training_data_button.IsEnabled(state->active_count != 0);
        state->primary_button.IsEnabled(
            state->selecting_training_data ||
            (state->training_busy && !state->cancel_requested &&
                configuration_.actions.cancel_lora) ||
            (!state->busy && !restoring_lora_model_ && state->model_available &&
                state->trainer_state == TrainerInstallState::ready && eligible != 0));
        if (!state->selecting_training_data) {
            state->primary_button.Content(winrt::box_value(state->training_busy
                ? (state->cancel_requested ? L"正在取消…" : L"取消訓練") : L"開始訓練"));
        }
        refresh_estimated_steps();
    };
    *refresh_training_count = refresh_training_selection;
    const auto load_base_parameters = [](DialogState& state, std::int32_t index) {
        if (index < 0 || state.base_run_ids[static_cast<std::size_t>(index)] <= 0) {
            state.rank.Text(L"8");
            state.alpha.Text(L"16");
            state.dropout.Text(L"0");
            state.target_modules.Text(L"q_proj,v_proj");
            return;
        }
        const auto& parameters = state.base_parameters[
            static_cast<std::size_t>(index)];
        state.rank.Text(std::to_wstring(parameters.rank));
        state.alpha.Text(std::format(L"{}", parameters.alpha));
        state.dropout.Text(std::format(L"{}", parameters.dropout));
        state.target_modules.Text(to_hstring(parameters.target_modules));
    };
    const auto reload_training_base =
        [this, weak_dialog, refresh_training_selection,
         load_base_parameters](bool reload_training_items) {
            const auto state = weak_dialog.lock();
            if (!state || state->closed) return;
            const auto index = state->training_base.SelectedIndex();
            if (index < 0 || static_cast<std::size_t>(index) >=
                    state->base_run_ids.size()) {
                return;
            }
            state->training_base_summary.Text(
                state->base_run_ids[static_cast<std::size_t>(index)] <= 0
                    ? L"Base model" :
                std::format(L"訓練 #{} · {}",
                    state->base_run_ids[static_cast<std::size_t>(index)],
                    std::wstring{}));
            load_base_parameters(*state, index);
            if (reload_training_items) {
                if (!load_training_items(
                        {}, state->base_run_ids[static_cast<std::size_t>(index)] < 0
                                ? 0
                                : state->base_run_ids[static_cast<std::size_t>(index)])) {
                    state->status.Text(L"無法讀取此基底可用的訓練資料。");
                    return;
                }
                state->items = std::move(configuration_.training_items);
                state->deleted_items.assign(state->items.size(), false);
                state->active_count = state->items.size();
                state->current_page = 0;
            }
            refresh_training_selection();
        };
    state->training_base.SelectionChanged(
        [weak_dialog, reload_training_base](const auto&, const auto&) {
            const auto state = weak_dialog.lock();
            if (!state || state->rebuilding_base_choices) return;
            reload_training_base(true);
        });
    // SelectedIndex was assigned before the handler existed. Refresh the
    // dependent WinRT controls explicitly while reusing the metadata loaded
    // before the visual tree was created.
    reload_training_base(false);
    state->only_selected_sentences.Toggled(
        [state, refresh_training_selection](const auto&, const auto&) {
            const auto strength = static_cast<llavon::service::LoraTrainingStrength>(
                state->training_strength.SelectedIndex());
            const bool supports_remember_mode = state->only_selected_sentences.IsOn() &&
                strength != llavon::service::LoraTrainingStrength::ultra_low;
            state->train_until_remembered.IsEnabled(supports_remember_mode);
            if (!supports_remember_mode) state->train_until_remembered.IsOn(false);
            refresh_training_selection();
        });
    state->train_until_remembered.Toggled(
        [refresh_estimated_steps](const auto&, const auto&) {
            refresh_estimated_steps();
        });
    for (const auto& field : {state->batch_size, state->gradient_accumulation,
                              state->epochs, state->max_steps}) {
        field.TextChanged([refresh_estimated_steps](const auto&, const auto&) {
            refresh_estimated_steps();
        });
    }
    const auto request_setup_action = [this, state](LoraAction action, const wchar_t* failure) {
        const bool result = configuration_.actions.lora_model_action
                                ? configuration_.actions.lora_model_action(action)
                                : false;
        if (!result) {
            state->status.Text(failure);
        }
    };
    state->check_updates.Click([request_setup_action](const auto&, const auto&) {
        request_setup_action(LoraAction::check_updates, L"無法開始檢查更新。");
    });
    state->download_model.Click([request_setup_action](const auto&, const auto&) {
        request_setup_action(LoraAction::download_model, L"無法開始下載基礎模型。");
    });
    state->cancel.Click([this](const auto&, const auto&) {
        if (configuration_.actions.cancel_lora) {
            configuration_.actions.cancel_lora();
        }
    });
    // The trainer always ships the CPU build; CUDA is an optional runtime
    // that the installed trainer downloads on request.
    const auto update_cuda_runtime_row = [state] {
        const auto runtime = state->cuda_runtime;
        state->install_cuda_runtime.IsEnabled(
            !state->busy && state->trainer_state == TrainerInstallState::ready &&
                runtime == CudaRuntimeState::not_installed);
        state->remove_cuda_runtime.IsEnabled(
            !state->busy && runtime == CudaRuntimeState::installed);
        state->remove_cuda_runtime.Visibility(
            runtime == CudaRuntimeState::installed ? Visibility::Visible : Visibility::Collapsed);
        state->install_cuda_runtime.Visibility(
            runtime == CudaRuntimeState::installed ? Visibility::Collapsed : Visibility::Visible);
        if (state->trainer_state != TrainerInstallState::ready) {
            show_setup_icon(state->cuda_runtime_icons, SetupIcon::inactive);
            state->cuda_runtime_status.Text(L"安裝訓練器後可用");
        } else if (runtime == CudaRuntimeState::installed) {
            show_setup_icon(state->cuda_runtime_icons, SetupIcon::ready);
            state->cuda_runtime_status.Text(L"已安裝，有 NVIDIA 顯示卡時會自動使用");
        } else if (runtime == CudaRuntimeState::not_installed) {
            show_setup_icon(state->cuda_runtime_icons, SetupIcon::inactive);
            state->cuda_runtime_status.Text(L"未安裝，目前使用 CPU 訓練");
        } else if (runtime == CudaRuntimeState::unsupported) {
            show_setup_icon(state->cuda_runtime_icons, SetupIcon::attention);
            state->cuda_runtime_status.Text(L"請先更新訓練器");
        } else {
            show_setup_icon(state->cuda_runtime_icons, SetupIcon::inactive);
            state->cuda_runtime_status.Text(L"正在確認安裝狀態");
        }
    };
    state->install_trainer.Click([request_setup_action](const auto&, const auto&) {
        request_setup_action(LoraAction::install_trainer, L"無法開始下載 LoRA 訓練器。");
    });
    state->install_cuda_runtime.Click([request_setup_action](const auto&, const auto&) {
        request_setup_action(LoraAction::install_cuda_runtime, L"無法開始下載 CUDA 加速元件。");
    });
    state->remove_cuda_runtime.Click([request_setup_action](const auto&, const auto&) {
        request_setup_action(LoraAction::remove_cuda_runtime, L"無法移除 CUDA 加速元件。");
    });
    state->cancel_trainer.Click([this](const auto&, const auto&) {
        if (configuration_.actions.cancel_lora) configuration_.actions.cancel_lora();
    });
    const auto refresh_apply_state = [state] {
        const bool pending = !state->output_model_path.empty() &&
                             !state->model_applied;
        state->reload_model.Visibility(
            pending ? Visibility::Visible : Visibility::Collapsed);
        state->secondary_button.Content(winrt::box_value(
            pending ? L"套用新模型並關閉" : (state->training_busy ? L"背景執行" : L"關閉")));
    };
    const auto apply_new_model = [this, state, refresh_apply_state] {
        if (state->output_model_path.empty() || state->model_applied) return true;
        const bool result = configuration_.actions.save_model_path
                                ? configuration_.actions.save_model_path(
                                      std::filesystem::path(state->output_model_path))
                                : false;
        if (result) {
            configuration_.model_path = state->output_model_path;
            model_path_.Text(to_hstring(configuration_.model_path));
            update_model_path_save_state();
            refresh_short_term_memory();
            state->model_applied = true;
            state->status.Text(L"新模型已套用。");
        } else {
            state->status.Text(L"無法套用新模型，請重試。");
        }
        refresh_apply_state();
        return result;
    };
    state->reload_model.Click([apply_new_model](const auto&, const auto&) {
        apply_new_model();
    });

    const auto refresh_status = [this, state, refresh_training_selection, refresh_apply_state,
                                    update_cuda_runtime_row, reload_training_base] {
        const auto snapshot = configuration_.actions.get_lora_status
                                  ? configuration_.actions.get_lora_status()
                                  : std::nullopt;
        if (!snapshot) {
            state->status.Text(L"無法取得 LoRA 狀態。");
            state->setup_summary.Text(L"無法確認安裝狀態");
            if (!state->setup_expansion_initialized) {
                state->changing_setup_expansion = true;
                state->setup_expander.IsExpanded(true);
                state->changing_setup_expansion = false;
                state->setup_expansion_initialized = true;
            }
            return;
        }
        const auto& status = *snapshot;
        const bool checking_updates = status.stage == LoraOperationStage::checking_updates;
        const bool downloading_model = status.stage == LoraOperationStage::checking_model ||
                                       status.stage == LoraOperationStage::downloading_model;
        const bool trainer_busy = status.stage == LoraOperationStage::checking_trainer ||
                                  status.stage == LoraOperationStage::installing_trainer;
        const bool busy = checking_updates || downloading_model || trainer_busy ||
                          status.stage == LoraOperationStage::preparing_data ||
                          status.stage == LoraOperationStage::training ||
                          status.stage == LoraOperationStage::exporting_model;
        const std::wstring message = to_hstring(status.message).c_str();
        if (!checking_updates && !downloading_model && !trainer_busy &&
            !message.empty()) {
            state->status.Text(message);
        }
        const bool training_busy = status.stage == LoraOperationStage::preparing_data ||
                                   status.stage == LoraOperationStage::training ||
                                   status.stage == LoraOperationStage::exporting_model;
        if (training_busy) state->training_observed = true;
        state->busy = busy;
        state->training_busy = training_busy;
        const std::string status_fingerprint = status.base_model_fingerprint;
        const std::string status_revision = utf8::utf16to8(status.model_revision);
        const std::u16string status_base_output_path = status.base_model_output_path;
        const bool base_identity_changed =
            status_fingerprint != state->observed_base_fingerprint ||
            status_revision != state->observed_base_revision;
        if (base_identity_changed && !busy && !state->selecting_training_data &&
            !password_dialog_open_ && !restoring_lora_model_) {
            const auto refreshed_base = status_fingerprint.empty() ? std::nullopt :
                std::optional<LoraHistoryBaseView>{LoraHistoryBaseView{
                    .fingerprint = status_fingerprint,
                    .revision = status_revision,
                    .output_model_path = status_base_output_path,
                    .generation = LoraModelGeneration::current,
                }};
            LoraHistoryGeneration refreshed;
            try {
                refreshed = load_lora_history_generation(
                    configuration_, refreshed_base, LoraModelGeneration::current);
            } catch (...) {
                return;
            }
            const auto selected_index = state->training_base.SelectedIndex();
            const auto selected_id = selected_index >= 0
                ? state->base_run_ids[static_cast<std::size_t>(selected_index)] : 0;
            const std::string selected_fingerprint = selected_index >= 0
                ? state->base_fingerprints[static_cast<std::size_t>(selected_index)] : "";
            state->observed_base_fingerprint = status_fingerprint;
            state->observed_base_revision = status_revision;
            state->current_base = refreshed_base;
            state->history = std::move(refreshed.runs);
            state->catalog = std::move(refreshed.catalog);
            state->rebuilding_base_choices = true;
            state->training_base.Items().Clear();
            state->base_run_ids.clear();
            state->base_fingerprints.clear();
            state->base_revisions.clear();
            state->base_parameters.clear();
            for (const auto& base : lora_history_bases(
                    state->history, state->current_base, state->catalog)) {
                if (base.fingerprint.empty()) continue;
                state->base_run_ids.push_back(base.id);
                state->base_fingerprints.push_back(base.fingerprint);
                state->base_revisions.push_back(base.revision);
                state->base_parameters.emplace_back();
                ComboBoxItem item;
                item.Content(winrt::box_value(L"Base model " + std::wstring(
                    base.fingerprint.begin(), base.fingerprint.begin() +
                    std::min<std::size_t>(8, base.fingerprint.size()))));
                state->training_base.Items().Append(item);
            }
            for (const auto& run : state->history) {
                state->base_run_ids.push_back(run.id);
                state->base_fingerprints.emplace_back();
                state->base_revisions.emplace_back();
                state->base_parameters.push_back(DialogState::BaseParameters{
                    .rank = run.rank, .alpha = run.alpha, .dropout = run.dropout,
                    .target_modules = run.target_modules});
                ComboBoxItem item;
                item.Content(winrt::box_value(std::format(
                    L"#{}  {}", run.id, run.completed_local)));
                state->training_base.Items().Append(item);
            }
            if (state->base_run_ids.empty()) {
                state->base_run_ids.push_back(0);
                state->base_fingerprints.emplace_back();
                state->base_revisions.emplace_back();
                state->base_parameters.emplace_back();
                ComboBoxItem item;
                item.Content(winrt::box_value(L"Base model"));
                state->training_base.Items().Append(item);
            }
            const auto restored_index = find_lora_base_selection(
                state->base_run_ids, state->base_fingerprints,
                selected_id, selected_fingerprint);
            const bool selection_preserved = selected_id > 0
                ? state->base_run_ids[restored_index] == selected_id
                : !selected_fingerprint.empty() &&
                  state->base_fingerprints[restored_index] == selected_fingerprint;
            state->training_base.SelectedIndex(
                static_cast<std::int32_t>(restored_index));
            state->rebuilding_base_choices = false;
            close_history_picker();
            if (selection_preserved)
                refresh_training_selection();
            else
                reload_training_base(true);
        }
        if (!training_busy) state->cancel_requested = false;
        if (state->cancel_requested) state->status.Text(L"正在取消訓練並結束子程序…");
        state->model_available = status.model_available != 0;
        state->trainer_state = status.trainer_state;
        const bool trainer_installed = status.trainer_state != TrainerInstallState::missing;
        const bool trainer_ready = status.trainer_state == TrainerInstallState::ready;
        state->cuda_runtime = status.cuda_runtime;
        if (checking_updates) {
            state->checking_updates_observed = true;
        } else if (state->checking_updates_observed) {
            state->checking_updates_observed = false;
            state->model_checked = message.empty();
        }
        const bool model_update = status.model_available && status.model_update_available;
        const bool trainer_update =
            trainer_installed && status.trainer_update_available;
        const bool setup_needs_attention =
            !status.model_available || !trainer_ready ||
            model_update || trainer_update || downloading_model || trainer_busy;
        if (downloading_model || trainer_busy) {
            state->setup_summary.Text(L"正在安裝…");
        } else if (checking_updates) {
            state->setup_summary.Text(L"正在檢查更新…");
        } else if (!status.model_available && !trainer_installed) {
            state->setup_summary.Text(L"需要先下載基礎模型和訓練器");
        } else if (!status.model_available) {
            state->setup_summary.Text(L"需要先下載基礎模型");
        } else if (!trainer_installed) {
            state->setup_summary.Text(L"需要先下載 LoRA 訓練器");
        } else if (!trainer_ready) {
            state->setup_summary.Text(L"需要更新 LoRA 訓練器");
        } else if (model_update && trainer_update) {
            state->setup_summary.Text(L"可以開始訓練 · 基礎模型和訓練器有新版本");
        } else if (model_update) {
            state->setup_summary.Text(L"可以開始訓練 · 基礎模型有新版本");
        } else if (trainer_update) {
            state->setup_summary.Text(L"可以開始訓練 · 訓練器有新版本");
        } else {
            state->setup_summary.Text(L"可以開始訓練");
        }
        if (!state->setup_expansion_initialized ||
            (setup_needs_attention && !state->setup_needs_attention &&
             !state->setup_user_changed)) {
            state->changing_setup_expansion = true;
            state->setup_expander.IsExpanded(setup_needs_attention);
            state->changing_setup_expansion = false;
            state->setup_expansion_initialized = true;
        }
        state->setup_needs_attention = setup_needs_attention;
        const auto wide_text = [](std::u16string_view value) {
            std::wstring result;
            for (const auto character : value)
                result.push_back(static_cast<wchar_t>(character));
            return result;
        };
        const auto installed_version = !status.trainer_version.empty()
                                           ? wide_text(status.trainer_version)
                                           : std::wstring(L"未知版本");
        const bool trainer_release_known = !status.trainer_release_version.empty();
        if (trainer_busy) {
            show_setup_icon(state->trainer_icons, SetupIcon::update);
            state->trainer_status_detail.Text(message);
        } else if (checking_updates) {
            state->trainer_status_detail.Text(L"正在檢查…");
        } else if (!trainer_installed) {
            show_setup_icon(state->trainer_icons, SetupIcon::attention);
            state->trainer_status_detail.Text(L"尚未安裝");
        } else if (!trainer_ready) {
            show_setup_icon(state->trainer_icons, SetupIcon::attention);
            state->trainer_status_detail.Text(
                std::format(L"需要更新（目前 {}）", installed_version));
        } else if (trainer_update) {
            show_setup_icon(state->trainer_icons, SetupIcon::update);
            state->trainer_status_detail.Text(std::format(L"有新版本 {}（目前 {}）",
                wide_text(status.trainer_release_version), installed_version));
        } else if (!trainer_release_known) {
            show_setup_icon(state->trainer_icons, SetupIcon::ready);
            state->trainer_status_detail.Text(std::format(
                L"已安裝 {}，無法確認是否有新版本", installed_version));
        } else {
            show_setup_icon(state->trainer_icons, SetupIcon::ready);
            state->trainer_status_detail.Text(
                std::format(L"已是最新版本（{}）", installed_version));
        }
        const std::wstring trainer_warning = wide_text(status.trainer_message);
        state->trainer_warning.Text(trainer_warning);
        state->trainer_warning.Visibility(
            !trainer_busy && !checking_updates && !trainer_warning.empty()
                ? Visibility::Visible : Visibility::Collapsed);
        state->trainer_progress.Visibility(trainer_busy || checking_updates
            ? Visibility::Visible : Visibility::Collapsed);
        // The CUDA runtime download reports byte progress; the rest does not.
        state->trainer_progress.IsIndeterminate(status.progress <= 0);
        if (trainer_busy && status.progress > 0)
            state->trainer_progress.Value(status.progress * 100);
        state->install_trainer.IsEnabled(!busy);
        state->install_trainer.Content(winrt::box_value(
            trainer_installed ? L"更新" : L"下載"));
        state->install_trainer.Visibility(
            !trainer_busy && (!trainer_ready || trainer_update)
                ? Visibility::Visible : Visibility::Collapsed);
        state->cancel_trainer.Visibility(status.stage == LoraOperationStage::installing_trainer
                                             ? Visibility::Visible
                                             : Visibility::Collapsed);
        state->check_updates.IsEnabled(!busy);
        update_cuda_runtime_row();

        state->progress.Visibility(
            training_busy ? Visibility::Visible : Visibility::Collapsed);
        state->progress.IsIndeterminate(
            training_busy && status.stage == LoraOperationStage::exporting_model);
        if (!state->progress.IsIndeterminate()) {
            state->progress.Value(std::clamp(status.progress, 0.0, 1.0) * 100.0);
        }

        const bool model_progress_known = status.stage == LoraOperationStage::downloading_model;
        state->download_progress.Visibility(
            downloading_model || checking_updates
                ? Visibility::Visible
                : Visibility::Collapsed);
        state->download_progress.IsIndeterminate(!model_progress_known);
        if (model_progress_known) {
            const double progress = std::clamp(status.progress, 0.0, 1.0) * 100.0;
            state->download_progress.Value(progress);
            show_setup_icon(state->model_icons, SetupIcon::update);
            state->model_status_detail.Text(std::format(
                L"正在下載… {}%", static_cast<int>(std::lround(progress))));
        } else if (downloading_model) {
            show_setup_icon(state->model_icons, SetupIcon::update);
            state->model_status_detail.Text(L"正在準備下載…");
        } else if (checking_updates) {
            state->model_status_detail.Text(L"正在檢查…");
        } else if (!status.model_available) {
            show_setup_icon(state->model_icons, SetupIcon::attention);
            state->model_status_detail.Text(L"尚未下載，下載後才能訓練");
        } else if (model_update) {
            show_setup_icon(state->model_icons, SetupIcon::update);
            state->model_status_detail.Text(L"有新版本可下載");
        } else {
            show_setup_icon(state->model_icons, SetupIcon::ready);
            state->model_status_detail.Text(
                state->model_checked ? L"已是最新版本" : L"已下載");
        }

        state->download_model.IsEnabled(!busy);
        state->download_model.Content(winrt::box_value(
            status.model_available ? L"更新" : L"下載"));
        state->download_model.Visibility(
            !downloading_model && (!status.model_available || model_update)
                ? Visibility::Visible
                : Visibility::Collapsed);
        state->cancel.Visibility(
            downloading_model ? Visibility::Visible : Visibility::Collapsed);
        refresh_training_selection();
        const std::u16string completed_model_path = status.output_model_path;
        if (state->training_observed && !completed_model_path.empty() &&
            configuration_.model_path != completed_model_path) {
            configuration_.model_path = completed_model_path;
            model_path_.Text(to_hstring(completed_model_path));
            update_model_path_save_state();
        }
        const bool completed_for_dialog =
            !completed_model_path.empty() &&
            state->training_observed;
        const std::u16string output_model_path =
            completed_for_dialog ? completed_model_path : u"";
        if (state->output_model_path != output_model_path) {
            state->output_model_path = output_model_path;
            state->model_applied = false;
            if (!output_model_path.empty()) {
                configuration_.model_path = output_model_path;
                model_path_.Text(to_hstring(output_model_path));
                update_model_path_save_state();
                state->status.Text(L"訓練完成，請套用新模型。");
            }
        }
        refresh_apply_state();
    };

    state->timer = DispatcherTimer();
    state->timer.Interval(std::chrono::milliseconds(500));
    state->timer.Tick([refresh_status](const auto&, const auto&) { refresh_status(); });
    refresh_status();
    state->timer.Start();
    lora_dialog_timer_ = state->timer;
    const auto close_dialog = [this, state] {
        if (state->closed) return;
        close_history_picker();
        state->closed = true;
        state->timer.Stop();
        if (state->training_items) state->training_items.Items().Clear();
        state->items.clear();
        configuration_.training_items.clear();
        lora_dialog_timer_ = nullptr;
        const auto children = shell_.Children();
        std::uint32_t index = 0;
        if (children.IndexOf(state->overlay, index)) {
            children.RemoveAt(index);
        }
        children.GetAt(0).as<Control>().IsEnabled(true);
        named<Button>(shell_, L"LoraButton").Focus(FocusState::Programmatic);
        lora_dialog_open_ = false;
        close_lora_dialog_ = {};
    };
    close_lora_dialog_ = close_dialog;
    const auto apply_and_close = [this, state, apply_new_model, close_dialog] {
        if (restoring_lora_model_) return;
        if (!state->output_model_path.empty() && !state->model_applied &&
            !apply_new_model()) {
            return;
        }
        close_dialog();
    };
    state->secondary_button.Click([apply_and_close](const auto&, const auto&) {
        apply_and_close();
    });
    state->overlay.KeyDown([apply_and_close](
        const auto&, const winrt::Microsoft::UI::Xaml::Input::KeyRoutedEventArgs& args) {
        if (static_cast<int>(args.Key()) == VK_ESCAPE) {
            args.Handled(true);
            apply_and_close();
        }
    });

    state->primary_button.Click(
        [this, state, refresh_training_selection, refresh_apply_state](
            const auto&, const auto&) {
            if (state->selecting_training_data) {
                state->selecting_training_data = false;
                state->content.Content(state->main_page);
                state->title.Text(L"訓練個人化模型");
                state->primary_button.Content(winrt::box_value(L"開始訓練"));
                Grid::SetColumnSpan(state->primary_button, 1);
                state->secondary_button.Visibility(Visibility::Visible);
                refresh_training_selection();
                return;
            }
            if (state->training_busy) {
                if (!state->cancel_requested && configuration_.actions.cancel_lora) {
                    state->cancel_requested = true;
                    configuration_.actions.cancel_lora();
                    state->status.Text(L"正在取消訓練並結束子程序…");
                    refresh_training_selection();
                }
                return;
            }
            try {
                const auto parse_integer = [](const TextBox& box) {
                    const std::wstring value = box.Text().c_str();
                    std::size_t consumed = 0;
                    const long long parsed = std::stoll(value, &consumed);
                    if (consumed != value.size() ||
                        parsed < std::numeric_limits<std::int32_t>::min() ||
                        parsed > std::numeric_limits<std::int32_t>::max()) {
                        throw std::invalid_argument("integer");
                    }
                    return static_cast<std::int32_t>(parsed);
                };
                const auto parse_real = [](const TextBox& box) {
                    const std::wstring value = box.Text().c_str();
                    std::size_t consumed = 0;
                    const double parsed = std::stod(value, &consumed);
                    if (consumed != value.size() || !std::isfinite(parsed)) {
                        throw std::invalid_argument("number");
                    }
                    return parsed;
                };

                const auto selected_base_index = static_cast<std::size_t>(
                    state->training_base.SelectedIndex());
                const auto selected_base_id =
                    state->base_run_ids[selected_base_index];
                const std::u16string dtype =
                    state->dtype.SelectedIndex() == 1 ? u"bfloat16" : u"float32";
                const std::u16string target_modules = to_utf16(state->target_modules.Text());
                LoraTrainingOptions options{
                    .base_run_id = selected_base_id < 0 ? 0 : selected_base_id,
                    .base_model_fingerprint = state->base_fingerprints[selected_base_index],
                    .base_model_revision = state->base_revisions[selected_base_index],
                    .rank = parse_integer(state->rank),
                    .alpha = parse_real(state->alpha),
                    .dropout = parse_real(state->dropout),
                    .batch_size = parse_integer(state->batch_size),
                    .gradient_accumulation = parse_integer(state->gradient_accumulation),
                    .epochs = parse_integer(state->epochs),
                    .max_steps = parse_integer(state->max_steps),
                    .learning_rate = parse_real(state->learning_rate),
                    .weight_decay = parse_real(state->weight_decay),
                    .warmup_steps = parse_integer(state->warmup_steps),
                    .max_gradient_norm = parse_real(state->max_gradient_norm),
                    .save_every = parse_integer(state->save_every),
                    .device = state->device.SelectedIndex() == 1
                                  ? 2
                                  : (state->device.SelectedIndex() == 2 ? 1 : 0),
                    .seed = parse_integer(state->seed),
                    .shuffle = state->shuffle.IsOn(),
                    .max_sequence_length = parse_integer(state->max_sequence_length),
                    .dtype = dtype,
                    .target_modules = target_modules,
                    .strength = static_cast<service::LoraTrainingStrength>(
                        state->training_strength.SelectedIndex()),
                    .only_manually_selected = state->only_selected_sentences.IsOn(),
                    .train_until_remembered = state->train_until_remembered.IsOn(),
                    .only_train_incorrect = state->only_train_incorrect.IsOn(),
                    .use_candidate_loss = state->use_candidate_loss.IsOn(),
                    .stabilize_intruders = state->stabilize_intruders.IsOn(),
                };

                if (options.rank <= 0 || options.alpha <= 0 ||
                    options.dropout < 0 || options.dropout >= 1 ||
                    options.batch_size <= 0 || options.gradient_accumulation <= 0 ||
                    options.epochs <= 0 || options.max_steps == 0 ||
                    options.max_steps < -1 ||
                    options.learning_rate <= 0 || options.weight_decay < 0 ||
                    options.warmup_steps < 0 || options.max_gradient_norm < 0 ||
                    options.save_every < 0 || options.max_sequence_length <= 1 ||
                    target_modules.empty()) {
                    throw std::invalid_argument("range");
                }

                std::vector<std::u16string> selected;
                for (std::size_t index = 0; index < state->items.size(); ++index) {
                    if (!state->deleted_items[index] &&
                        (!options.only_manually_selected || state->items[index].revice)) {
                        selected.push_back(state->items[index].event_id);
                    }
                }
                if (selected.empty()) {
                    state->status.Text(L"目前沒有符合條件的訓練資料。");
                    return;
                }
                show_password_dialog(
                    false,
                    [this, state, options, selected, refresh_apply_state,
                        refresh_training_selection](std::u16string_view password) mutable
                        -> winrt::Windows::Foundation::IAsyncOperation<bool> {
                        if (state->closed) co_return false;
                        state->progress.IsIndeterminate(true);
                        state->progress.Visibility(Visibility::Visible);
                        state->status.Text(L"正在由 service 儲存資料選擇…");
                        const auto callback = configuration_.actions.start_lora_training;
                        const auto alive = restore_ui_alive_;
                        bool result = false;
                        co_await run_in_background([&] {
                            if (callback) result = callback(selected, options, password);
                            return result;
                        });
                        if (!alive->load(std::memory_order_acquire)) co_return false;
                        if (result) {
                            state->training_observed = true;
                            state->busy = true;
                            state->training_busy = true;
                            state->cancel_requested = false;
                            state->output_model_path.clear();
                            state->model_applied = false;
                            refresh_apply_state();
                            refresh_training_selection();
                            state->status.Text(L"訓練已啟動，關閉視窗後仍會在背景繼續。");
                        } else {
                            state->progress.Visibility(Visibility::Collapsed);
                            state->status.Text(L"無法儲存訓練資料選擇，請稍後再試。");
                        }
                        co_return result;
                    },
                    true);
            } catch (...) {
                state->progress.Visibility(Visibility::Collapsed);
                state->status.Text(L"參數格式或範圍不正確，請檢查所有欄位。");
            }
        });

    state->overlay.Loaded([button = state->secondary_button](const auto&, const auto&) {
        button.Focus(FocusState::Programmatic);
    });
    shell_.Children().GetAt(0).as<Control>().IsEnabled(false);
    shell_.Children().Append(state->overlay);
    lora_dialog_open_ = true;
    if (configuration_.actions.lora_model_action)
        configuration_.actions.lora_model_action(LoraAction::check_updates);
}

void SettingsWindow::add_custom_name_row(
    std::u16string name, std::vector<std::u16string> readings) {
    if (!custom_names_panel_) {
        return;
    }

    CustomNameRow row;
    row.container = ui::load_xaml_resource(IDR_CUSTOM_NAME_ROW_XAML).as<Grid>();
    row.name = named<TextBox>(row.container, L"Name");
    row.name.Text(to_hstring(name));
    row.pronunciations = named<StackPanel>(row.container, L"Pronunciations");
    row.remove_button = named<Button>(row.container, L"RemoveButton");

    const Button remove_button = row.remove_button;
    const TextBox name_box = row.name;
    row.name.TextChanged([this, name_box](const auto&, const auto&) {
        refresh_custom_name_pronunciations(name_box);
    });
    row.remove_button.Click([this, remove_button](const auto&, const auto&) {
        remove_custom_name_row(remove_button);
    });

    custom_name_rows_.push_back(row);
    custom_names_panel_.Children().Append(row.container);
    refresh_custom_name_pronunciations(name_box);
    auto& added_row = custom_name_rows_.back();
    for (std::size_t index = 0;
         index < readings.size() && index < added_row.reading_choices.size(); ++index) {
        auto& choice = added_row.reading_choices[index];
        for (std::uint32_t item = 0; item < choice.Items().Size(); ++item) {
            const auto value = winrt::unbox_value<winrt::hstring>(choice.Items().GetAt(item));
            if (to_utf16(value) == readings[index]) {
                choice.SelectedIndex(static_cast<std::int32_t>(item));
                break;
            }
        }
    }
    update_custom_names_save_state();
    if (name.empty()) {
        name_box.Focus(FocusState::Programmatic);
    }
}

void SettingsWindow::remove_custom_name_row(const Button& remove_button) {
    if (!custom_names_panel_) {
        return;
    }
    for (std::size_t index = 0; index < custom_name_rows_.size(); ++index) {
        if (custom_name_rows_[index].remove_button == remove_button) {
            custom_names_panel_.Children().RemoveAt(static_cast<std::uint32_t>(index));
            custom_name_rows_.erase(custom_name_rows_.begin() +
                                    static_cast<std::ptrdiff_t>(index));
            break;
        }
    }
    update_custom_names_save_state();
}

void SettingsWindow::refresh_custom_name_pronunciations(const TextBox& name_box) {
    auto row = std::find_if(custom_name_rows_.begin(), custom_name_rows_.end(),
                            [&name_box](const CustomNameRow& candidate) {
                                return candidate.name == name_box;
                            });
    if (row == custom_name_rows_.end() || !row->pronunciations) {
        return;
    }

    row->pronunciations.Children().Clear();
    row->reading_choices.clear();
    row->missing_pronunciation = false;

    const std::u16string name = trim(to_utf16(name_box.Text()));
    if (name.empty()) {
        update_custom_names_save_state();
        return;
    }

    const auto characters = split_characters(name);
    if (!characters) {
        row->missing_pronunciation = true;
        auto warning = ui::load_xaml_resource(IDR_CUSTOM_NAME_WARNING_XAML).as<TextBlock>();
        warning.Text(L"名字含有無效字元。");
        row->pronunciations.Children().Append(warning);
        update_custom_names_save_state();
        return;
    }

    for (const auto& [character, character_text] : *characters) {

        const auto& readings = lookup_bopomofo(character);
        if (readings.empty()) {
            row->missing_pronunciation = true;
            const std::u16string missing = u"「" + character_text + u"」查無注音";
            const auto missing_text = to_hstring(missing);
            auto warning = ui::load_xaml_resource(IDR_CUSTOM_NAME_WARNING_XAML).as<TextBlock>();
            warning.Text(missing_text);
            row->pronunciations.Children().Append(warning);
            continue;
        }

        ComboBox choice = ui::load_xaml_resource(IDR_CUSTOM_NAME_READING_XAML).as<ComboBox>();
        choice.Header(winrt::box_value(to_hstring(character_text)));
        for (const auto& reading : readings) {
            choice.Items().Append(winrt::box_value(to_hstring(reading)));
        }
        choice.SelectedIndex(0);
        const std::u16string accessible_name = character_text + u"的注音";
        Automation::AutomationProperties::SetName(choice, to_hstring(accessible_name));
        choice.SelectionChanged(
            [this](const auto&, const auto&) { update_custom_names_save_state(); });
        row->reading_choices.push_back(choice);
        row->pronunciations.Children().Append(choice);
    }

    update_custom_names_save_state();
}

const std::vector<std::u16string>& SettingsWindow::lookup_bopomofo(
    char32_t character) const {
    return BopomofoTable::instance().lookup(character);
}

bool SettingsWindow::collect_custom_names(std::vector<CustomNameEntry>& entries) const {
    entries.clear();
    entries.reserve(custom_name_rows_.size());
    for (const auto& row : custom_name_rows_) {
        std::u16string name = trim(to_utf16(row.name.Text()));
        if (name.empty()) continue;
        if (row.missing_pronunciation || row.reading_choices.empty()) return false;

        std::vector<std::u16string> readings;
        readings.reserve(row.reading_choices.size());
        for (const auto& choice : row.reading_choices) {
            const auto selected = choice.SelectedItem();
            if (!selected) return false;
            readings.push_back(to_utf16(winrt::unbox_value<winrt::hstring>(selected)));
        }
        entries.push_back(CustomNameEntry{
            .name = std::move(name),
            .readings = std::move(readings),
        });
    }
    return true;
}

void SettingsWindow::save_custom_names() {
    if (!save_custom_names_button_ || !custom_names_note_ ||
        !configuration_.actions.save_custom_names) {
        return;
    }

    std::vector<CustomNameEntry> entries;
    if (!collect_custom_names(entries)) {
        custom_names_note_.Text(L"部分字元沒有可用的注音。");
        custom_names_note_.Visibility(Visibility::Visible);
        return;
    }

    std::vector<CustomNameOption> custom_names;
    custom_names.reserve(entries.size());
    for (const auto& entry : entries)
        custom_names.push_back({entry.name, entry.readings});
    if (configuration_.actions.save_custom_names(custom_names)) {
        saved_custom_names_ = std::move(entries);
        save_custom_names_button_.IsEnabled(false);
        custom_names_note_.Visibility(Visibility::Collapsed);
    } else {
        custom_names_note_.Text(L"無法儲存自訂名字，請稍後再試。");
        custom_names_note_.Visibility(Visibility::Visible);
    }
}

void SettingsWindow::update_custom_names_save_state() {
    if (!save_custom_names_button_ || !custom_names_note_) {
        return;
    }

    std::vector<CustomNameEntry> entries;
    const bool complete = collect_custom_names(entries);
    const bool changed = entries != saved_custom_names_;
    save_custom_names_button_.IsEnabled(complete && changed);
    if (!complete) {
        custom_names_note_.Text(L"部分字元沒有可用的注音。");
        custom_names_note_.Visibility(Visibility::Visible);
    } else if (changed) {
        custom_names_note_.Text(L"尚未儲存");
        custom_names_note_.Visibility(Visibility::Visible);
    } else {
        custom_names_note_.Visibility(Visibility::Collapsed);
    }
}

void SettingsWindow::browse_model_file() {
    winrt::com_ptr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(dialog.put())))) {
        model_note_.Text(L"無法開啟檔案選擇器。");
        model_note_.Visibility(Visibility::Visible);
        return;
    }

    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options))) {
        dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST |
                           FOS_PATHMUSTEXIST);
    }
    const COMDLG_FILTERSPEC filters[] = {
        {L"GGUF 模型 (*.gguf)", L"*.gguf"},
        {L"所有檔案 (*.*)", L"*.*"},
    };
    dialog->SetFileTypes(static_cast<UINT>(std::size(filters)), filters);
    dialog->SetDefaultExtension(L"gguf");
    dialog->SetTitle(L"選擇模型檔案");

    std::filesystem::path current_path(trim(to_utf16(model_path_.Text())));
    if (!current_path.empty()) {
        if (current_path.is_relative()) {
            current_path = module_directory().parent_path() / current_path;
        }
        current_path = current_path.lexically_normal();

        winrt::com_ptr<IShellItem> current_folder;
        const auto parent = current_path.parent_path();
        if (!parent.empty() &&
            SUCCEEDED(SHCreateItemFromParsingName(
                parent.c_str(), nullptr, IID_PPV_ARGS(current_folder.put())))) {
            dialog->SetFolder(current_folder.get());
        }
        const auto filename = current_path.filename().wstring();
        if (!filename.empty()) {
            dialog->SetFileName(filename.c_str());
        }
    }

    const HRESULT shown = dialog->Show(window_);
    if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return;
    if (FAILED(shown)) {
        model_note_.Text(L"無法選取模型檔案。");
        model_note_.Visibility(Visibility::Visible);
        return;
    }

    winrt::com_ptr<IShellItem> item;
    if (FAILED(dialog->GetResult(item.put()))) return;
    PWSTR selected_path = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &selected_path))) return;
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned_path(
        selected_path, CoTaskMemFree);
    model_path_.Text(owned_path.get());
}

void SettingsWindow::close_history_picker() {
    if (!history_picker_overlay_ || restoring_lora_model_) return;
    if (history_picker_new_export_ && configuration_.actions.prepare_model &&
        !history_picker_prepared_model_path_.empty()) {
        configuration_.actions.prepare_model(
            std::filesystem::path(history_picker_prepared_model_path_), ModelPreparation::discard);
    }
    if (shell_) {
        const auto children = shell_.Children();
        std::uint32_t index = 0;
        if (children.IndexOf(history_picker_overlay_, index)) children.RemoveAt(index);
    }
    history_picker_overlay_ = nullptr;
    history_picker_tree_ = nullptr;
    history_picker_graph_view_ = nullptr;
    history_picker_close_button_ = nullptr;
    history_picker_prepare_button_ = nullptr;
    history_picker_progress_ = nullptr;
    history_picker_status_ = nullptr;
    history_picker_apply_button_ = nullptr;
    history_picker_prepared_model_path_.clear();
    history_picker_new_export_ = false;
    const auto anchor = std::exchange(history_picker_anchor_, nullptr);
    if (anchor) anchor.Focus(FocusState::Programmatic);
}

void SettingsWindow::show_history_picker(
    const Button& anchor,
    std::vector<LoraHistoryRunView> history,
    std::int64_t selected_id,
    std::int64_t applied_id,
    LoraHistoryTreeAction action,
    std::optional<LoraHistoryBaseView> current_base,
    std::vector<LoraHistoryBaseView> catalog,
    std::function<void(std::int64_t)> on_action,
    LoraHistoryGeneration legacy) {
    close_history_picker();

    Grid overlay;
    overlay.Background(SolidColorBrush(winrt::Windows::UI::Color{144, 0, 0, 0}));
    overlay.TabFocusNavigation(
        winrt::Microsoft::UI::Xaml::Input::KeyboardNavigationMode::Cycle);

    Border panel;
    const bool dark = system_uses_dark_theme();
    panel.Background(dark ? solid_brush(39, 39, 39) : solid_brush(249, 249, 249));
    panel.BorderBrush(dark ? solid_brush(73, 73, 73) : solid_brush(216, 216, 216));
    panel.BorderThickness(Thickness{1, 1, 1, 1});
    panel.CornerRadius(CornerRadius{12, 12, 12, 12});
    panel.Padding(Thickness{16, 16, 16, 16});
    panel.HorizontalAlignment(HorizontalAlignment::Center);
    panel.VerticalAlignment(VerticalAlignment::Center);

    Grid layout;
    layout.RowDefinitions().Append(RowDefinition{});
    layout.RowDefinitions().GetAt(0).Height(GridLength{1, GridUnitType::Auto});
    layout.RowDefinitions().Append(RowDefinition{});
    layout.RowDefinitions().GetAt(1).Height(GridLength{1, GridUnitType::Auto});
    if (action == LoraHistoryTreeAction::apply_model) {
        layout.RowDefinitions().Append(RowDefinition{});
        layout.RowDefinitions().GetAt(2).Height(GridLength{1, GridUnitType::Auto});
    }
    Button close_button;
    close_button.Content(winrt::box_value(L"關閉"));
    close_button.MinWidth(72);
    close_button.HorizontalAlignment(HorizontalAlignment::Right);
    close_button.Margin(Thickness{0, 0, 0, 8});
    close_button.Click([this](const auto&, const auto&) { close_history_picker(); });
    layout.Children().Append(close_button);

    auto tree_view = make_lora_history_tree(std::move(history), selected_id,
        applied_id, action, std::move(current_base), std::move(catalog),
        [this, action, callback = std::move(on_action)](std::int64_t id) {
            if (action == LoraHistoryTreeAction::choose_training_base)
                close_history_picker();
            callback(id);
        });
    const auto tree = tree_view.root;
    ContentControl tree_container;
    tree_container.Content(tree);
    Grid::SetRow(tree_container, 1);
    layout.Children().Append(tree_container);
    const bool has_legacy = !legacy.runs.empty() || !legacy.catalog.empty();
    SelectorBar generation_tabs{nullptr};
    Grid legacy_tree{nullptr};
    UIElement activity_row{nullptr};
    if (has_legacy) {
        legacy_tree = make_lora_history_tree(std::move(legacy.runs), -1, -1,
            LoraHistoryTreeAction::view_only, std::nullopt, std::move(legacy.catalog),
            [](std::int64_t) {}).root;
        generation_tabs = SelectorBar();
        generation_tabs.HorizontalAlignment(HorizontalAlignment::Left);
        generation_tabs.VerticalAlignment(VerticalAlignment::Top);
        SelectorBarItem current_tab;
        current_tab.Text(L"目前");
        current_tab.IsSelected(true);
        SelectorBarItem legacy_tab;
        legacy_tab.Text(L"舊版");
        generation_tabs.Items().Append(current_tab);
        generation_tabs.Items().Append(legacy_tab);
        layout.Children().Append(generation_tabs);
    }
    if (action == LoraHistoryTreeAction::apply_model) {
        StackPanel activity;
        activity.Spacing(4);
        activity.Margin(Thickness{0, 4, 0, 0});
        Grid progress_host;
        progress_host.Height(4);
        progress_host.HorizontalAlignment(HorizontalAlignment::Stretch);
        progress_host.Visibility(Visibility::Collapsed);
        Border progress_track;
        progress_track.Background(dark ? solid_brush(65, 65, 65) :
            solid_brush(210, 217, 225));
        progress_track.CornerRadius(CornerRadius{2, 2, 2, 2});
        progress_host.Children().Append(progress_track);
        ProgressBar progress;
        progress.IsIndeterminate(true);
        progress.HorizontalAlignment(HorizontalAlignment::Stretch);
        progress.Height(4);
        progress.Background(SolidColorBrush(winrt::Windows::UI::Color{0, 0, 0, 0}));
        progress_host.Children().Append(progress);
        TextBlock status;
        status.FontSize(12);
        status.TextWrapping(TextWrapping::Wrap);
        status.Visibility(Visibility::Collapsed);
        activity.Children().Append(progress_host);
        activity.Children().Append(status);
        Button apply_button;
        apply_button.Content(winrt::box_value(L"套用並關閉"));
        apply_button.MinWidth(150);
        apply_button.HorizontalAlignment(HorizontalAlignment::Right);
        apply_button.Visibility(Visibility::Collapsed);
        Grid::SetColumn(apply_button, 1);
        tree.Children().GetAt(2).as<Grid>().Children().Append(apply_button);
        Grid::SetRow(activity, 2);
        layout.Children().Append(activity);
        activity_row = activity;
        history_picker_progress_ = progress_host;
        history_picker_status_ = status;
        history_picker_apply_button_ = apply_button;
        apply_button.Click([this](const auto&, const auto&) {
            if (restoring_lora_model_ || history_picker_prepared_model_path_.empty() ||
                !configuration_.actions.save_model_path)
                return;
            history_picker_close_button_.IsEnabled(false);
            history_picker_apply_button_.IsEnabled(false);
            history_picker_progress_.Visibility(Visibility::Visible);
            history_picker_status_.Visibility(Visibility::Collapsed);
            // The service may load the model before persisting its path. Once
            // application starts, a failed save must not discard that file.
            const bool newly_exported = std::exchange(history_picker_new_export_, false);
            const auto callback = configuration_.actions.save_model_path;
            if (!begin_lora_history_operation(
                    history_picker_prepared_model_path_,
                    [callback](
                        std::u16string_view path) { return callback(std::filesystem::path(path)); },
                    true,
                    [this](bool success) {
                        model_history_button_.IsEnabled(true);
                        if (success) {
                            history_picker_new_export_ = false;
                            model_note_.Text(L"模型已套用。");
                            model_note_.Visibility(Visibility::Visible);
                            close_history_picker();
                            return;
                        }
                        history_picker_close_button_.IsEnabled(true);
                        history_picker_apply_button_.IsEnabled(true);
                        history_picker_progress_.Visibility(Visibility::Collapsed);
                        history_picker_status_.Text(L"套用失敗");
                        history_picker_status_.Visibility(Visibility::Visible);
                    })) {
                history_picker_new_export_ = newly_exported;
                history_picker_close_button_.IsEnabled(true);
                history_picker_apply_button_.IsEnabled(true);
                history_picker_progress_.Visibility(Visibility::Collapsed);
                history_picker_status_.Text(L"無法開始套用");
                history_picker_status_.Visibility(Visibility::Visible);
            }
        });
    }
    if (has_legacy) {
        generation_tabs.SelectionChanged(
            [this, tree_container, tree, legacy_tree, activity_row,
             confirm = tree_view.confirm](const SelectorBar& sender, const auto&) {
                const bool showing_current = sender.SelectedItem() == sender.Items().GetAt(0);
                tree_container.Content(showing_current ? tree : legacy_tree);
                if (activity_row) {
                    activity_row.Visibility(showing_current ? Visibility::Visible
                                                            : Visibility::Collapsed);
                }
                history_picker_prepare_button_ = showing_current ? confirm : nullptr;
            });
    }
    panel.Child(layout);
    overlay.Children().Append(panel);

    const auto resize_tree = [panel, tree, legacy_tree, action](double width, double height) {
        tree.Width(std::clamp(width - 96.0, 0.0, 640.0));
        tree.Height(std::clamp(height -
            (action == LoraHistoryTreeAction::apply_model ? 152.0 : 96.0),
            0.0, 560.0));
        if (legacy_tree) {
            legacy_tree.Width(tree.Width());
            legacy_tree.Height(tree.Height());
        }
        panel.Width(tree.Width() + 34.0);
    };
    resize_tree(shell_.ActualWidth(), shell_.ActualHeight());
    overlay.SizeChanged([resize_tree](const auto&, const auto& args) {
        const auto size = args.NewSize();
        resize_tree(size.Width, size.Height);
    });
    overlay.KeyDown([this](
        const auto&, const winrt::Microsoft::UI::Xaml::Input::KeyRoutedEventArgs& args) {
        if (static_cast<int>(args.Key()) == VK_ESCAPE) {
            args.Handled(true);
            close_history_picker();
        }
    });

    history_picker_overlay_ = overlay;
    history_picker_tree_ = tree_container;
    history_picker_graph_view_ = tree_view.graph_view;
    history_picker_anchor_ = anchor;
    history_picker_prepare_button_ = tree_view.confirm;
    history_picker_close_button_ = close_button;
    shell_.Children().Append(overlay);
    close_button.Focus(FocusState::Programmatic);
}

void SettingsWindow::show_model_history_tree() {
    try {
        const auto current_base = current_lora_base(configuration_);
        auto history = load_lora_history_snapshot(configuration_);
        auto catalog = load_lora_base_models_snapshot(configuration_);
        auto legacy = lora_history_generation(
            history, catalog, current_base, LoraModelGeneration::legacy);
        auto current = lora_history_generation(
            history, catalog, current_base, LoraModelGeneration::current);
        history = std::move(current.runs);
        catalog = std::move(current.catalog);
        const auto applied = applied_history_id(history, configuration_.model_path,
            configuration_.base_model_path, current_base, catalog);
        const auto bases = lora_history_bases(history, current_base, catalog);
        const bool applied_exists = std::ranges::any_of(bases,
            [&](const auto& base) { return base.id == applied; }) ||
            std::ranges::any_of(history,
                [&](const auto& run) { return run.id == applied; });
        const auto chosen = applied_exists ? applied :
            (!bases.empty() ? bases.front().id :
             (history.empty() ? 0 : history.back().id));
        auto paths = std::make_shared<std::unordered_map<
            std::int64_t, std::u16string>>();
        for (const auto& base : bases) {
            if (!base.output_model_path.empty()) {
                paths->emplace(base.id, base.output_model_path);
                continue;
            }
            const auto source = std::ranges::find_if(history, [&](const auto& run) {
                return run.base_model_fingerprint == base.fingerprint;
            });
            const auto path_source = source != history.end() ? source : history.begin();
            if (path_source != history.end()) {
                paths->emplace(base.id,
                    (std::filesystem::path(path_source->output_model_path)
                        .parent_path().parent_path() /
                     (L"base-" + std::wstring(base.fingerprint.begin(),
                                               base.fingerprint.end())) /
                     L"base-Q4_K_M.gguf").u16string());
            }
        }
        paths->try_emplace(0, configuration_.base_model_path);
        for (const auto& run : history) paths->emplace(run.id, run.output_model_path);
        show_history_picker(model_history_button_, std::move(history), chosen, applied,
            LoraHistoryTreeAction::apply_model, current_base, std::move(catalog),
            [this, paths](std::int64_t id) {
                if (restoring_lora_model_ || !configuration_.actions.prepare_model) return;
                const auto found = paths->find(id);
                if (found == paths->end() || found->second.empty()) {
                    history_picker_status_.Text(L"此版本沒有模型檔案");
                    history_picker_status_.Visibility(Visibility::Visible);
                    return;
                }
                std::error_code path_error;
                if (id == 0 && !std::filesystem::is_regular_file(
                        std::filesystem::path(found->second), path_error)) {
                    history_picker_status_.Text(L"找不到原始 Base model 檔案");
                    history_picker_status_.Visibility(Visibility::Visible);
                    return;
                }
                history_picker_tree_.IsEnabled(false);
                history_picker_close_button_.IsEnabled(false);
                history_picker_progress_.Visibility(Visibility::Visible);
                history_picker_status_.Visibility(Visibility::Collapsed);
                const bool already_converted = std::filesystem::is_regular_file(
                    std::filesystem::path(found->second), path_error);
                model_history_button_.IsEnabled(false);
                const auto callback = configuration_.actions.prepare_model;
                if (!begin_lora_history_operation(
                        found->second,
                        [callback](std::u16string_view path) {
                            return callback(std::filesystem::path(path), ModelPreparation::prepare);
                        },
                        false,
                        [this, path = found->second,
                            newly_exported = !path_error && !already_converted](bool success) {
                            model_history_button_.IsEnabled(true);
                            if (success) {
                                history_picker_prepared_model_path_ = path;
                                history_picker_new_export_ = newly_exported;
                                history_picker_tree_.IsEnabled(true);
                                history_picker_graph_view_.IsEnabled(false);
                                history_picker_prepare_button_.Visibility(
                                    Visibility::Collapsed);
                                history_picker_close_button_.IsEnabled(true);
                                history_picker_progress_.Visibility(Visibility::Collapsed);
                                history_picker_apply_button_.Visibility(Visibility::Visible);
                                history_picker_apply_button_.Focus(FocusState::Programmatic);
                                return;
                            }
                            history_picker_tree_.IsEnabled(true);
                            history_picker_close_button_.IsEnabled(true);
                            history_picker_progress_.Visibility(Visibility::Collapsed);
                            history_picker_status_.Text(L"無法準備此模型");
                            history_picker_status_.Visibility(Visibility::Visible);
                        })) {
                    model_history_button_.IsEnabled(true);
                    history_picker_tree_.IsEnabled(true);
                    history_picker_close_button_.IsEnabled(true);
                    history_picker_progress_.Visibility(Visibility::Collapsed);
                    history_picker_status_.Text(L"無法開始準備模型");
                    history_picker_status_.Visibility(Visibility::Visible);
                }
            }, std::move(legacy));
    } catch (const winrt::hresult_error& error) {
        model_note_.Text(L"無法顯示訓練歷程：" + std::wstring(error.message()));
        model_note_.Visibility(Visibility::Visible);
    } catch (const std::exception& error) {
        model_note_.Text(L"無法顯示訓練歷程：" +
            std::wstring(winrt::to_hstring(error.what())));
        model_note_.Visibility(Visibility::Visible);
    }
}

bool SettingsWindow::begin_lora_history_operation(std::u16string model_path,
    std::function<bool(std::u16string_view)> operation, bool apply_model,
    std::function<void(bool)> finished) {
    if (restoring_lora_model_ || !operation) return false;
    if (lora_restore_worker_.joinable()) lora_restore_worker_.join();
    restoring_lora_model_ = true;
    const auto dispatcher = shell_.DispatcherQueue();
    const auto alive = restore_ui_alive_;
    try {
        lora_restore_worker_ = std::jthread([this, model_path = std::move(model_path),
                                                operation = std::move(operation), apply_model,
                                                dispatcher, alive, finished = std::move(finished)] {
            const bool success = operation(model_path);
            try {
                dispatcher.TryEnqueue([this, model_path, success, apply_model,
                                       alive, finished] {
                    if (!alive->load(std::memory_order_acquire)) return;
                    restoring_lora_model_ = false;
                    if (success && apply_model) {
                        configuration_.model_path = model_path;
                        model_path_.Text(to_hstring(model_path));
                        update_model_path_save_state();
                        refresh_short_term_memory();
                    }
                    finished(success);
                });
            } catch (...) {
            }
        });
        return true;
    } catch (...) {
        restoring_lora_model_ = false;
        return false;
    }
}

void SettingsWindow::save_model_path() {
    if (!model_path_ || !save_model_button_ || !model_note_ ||
        !configuration_.actions.save_model_path) {
        return;
    }

    const std::u16string path = trim(to_utf16(model_path_.Text()));
    if (path.empty()) {
        model_note_.Text(L"請先選擇模型檔案。");
        model_note_.Visibility(Visibility::Visible);
        return;
    }

    const bool result = configuration_.actions.save_model_path(std::filesystem::path(path));
    if (result) {
        configuration_.model_path = path;
        model_path_.Text(to_hstring(path));
        save_model_button_.IsEnabled(false);
        update_default_model_button();
        refresh_short_term_memory();
        model_note_.Visibility(Visibility::Collapsed);
    } else {
        model_note_.Text(L"無法載入模型；請確認檔案存在且為有效的 GGUF 模型。");
        model_note_.Visibility(Visibility::Visible);
    }
}

void SettingsWindow::switch_to_default_model() {
    if (!model_path_ || !model_note_ || configuration_.base_model_path.empty()) return;
    const std::filesystem::path default_path(configuration_.base_model_path);
    std::error_code error;
    if (!std::filesystem::is_regular_file(default_path, error)) {
        model_note_.Text(L"找不到預設模型；請重新執行安裝程式以下載模型。");
        model_note_.Visibility(Visibility::Visible);
        return;
    }
    model_path_.Text(to_hstring(configuration_.base_model_path));
    save_model_path();
}

void SettingsWindow::update_default_model_button() {
    if (!default_model_button_) return;
    const bool using_default = configuration_.base_model_path.empty() ||
        std::filesystem::path(configuration_.model_path).lexically_normal() ==
            std::filesystem::path(configuration_.base_model_path).lexically_normal();
    default_model_button_.Visibility(
        using_default ? Visibility::Collapsed : Visibility::Visible);
}

void SettingsWindow::update_model_path_save_state() {
    update_default_model_button();
    if (!model_path_ || !save_model_button_ || !model_note_) return;
    const std::u16string path = trim(to_utf16(model_path_.Text()));
    const bool changed = !path.empty() && path != configuration_.model_path;
    save_model_button_.IsEnabled(changed);
    if (path.empty()) {
        model_note_.Text(L"請指定模型檔案位置。");
        model_note_.Visibility(Visibility::Visible);
    } else if (changed) {
        model_note_.Text(L"套用時會重新載入模型。");
        model_note_.Visibility(Visibility::Visible);
    } else {
        model_note_.Visibility(Visibility::Collapsed);
    }
}

void SettingsWindow::show_active_inference() {
    if (!active_device_ || !active_device_tooltip_ || !inference_device_) return;
    const auto& runtime = configuration_.active_inference;
    const auto& active = runtime.device;
    const std::u16string active_name =
        !active.description.empty() ? active.description
                                    : (!active.name.empty() ? active.name : active.device_id);
    const auto active_name_text = to_hstring(active_name);
    const std::wstring backend(to_hstring(backend_label(active.backend)));
    active_device_.Text(std::format(L"使用中：{} · {}", std::wstring_view(active_name_text), backend));

    std::vector<std::wstring> details{L"後端：" + backend};
    if (active.backend != InferenceBackend::cpu && active.memory_total != 0) {
        details.push_back(std::format(L"顯示記憶體：{:.1f} GB",
            static_cast<double>(active.memory_total) / 1024.0 / 1024.0 / 1024.0));
    }
    if (!active.device_id.empty()) {
        details.push_back(L"裝置 ID：" + std::wstring(to_hstring(active.device_id)));
    }
    details.emplace_back(runtime.gpu_offload ? L"GPU offload：啟用" : L"GPU offload：未啟用");
    if (runtime.fell_back_to_cpu) {
        details.emplace_back(L"偏好裝置目前無法使用，已改用 CPU。");
    }

    StackPanel tooltip_content;
    tooltip_content.Spacing(4);
    tooltip_content.Children().Append(
        make_text(active_name_text.c_str(), body_text_size, FontWeights::SemiBold()));
    for (const auto& detail : details) {
        tooltip_content.Children().Append(make_text(detail.c_str(), caption_text_size));
    }
    active_device_tooltip_.Content(tooltip_content);

    std::wstring help(active_name_text);
    for (const auto& detail : details) help += L"，" + detail;
    Automation::AutomationProperties::SetHelpText(inference_device_, help);
}

void SettingsWindow::apply_inference_setting() {
    if (!inference_device_ || !note_ || !configuration_.actions.apply_inference) {
        return;
    }
    const std::int32_t selected_index = inference_device_.SelectedIndex();
    if (selected_index < 0 ||
        static_cast<std::size_t>(selected_index) >= inference_options_.size()) {
        note_.Text(L"請先選擇推論裝置。");
        return;
    }

    const auto& option = inference_options_[static_cast<std::size_t>(selected_index)];
    auto runtime = configuration_.actions.apply_inference(option.backend, option.device_id);
    if (runtime) {
        configuration_.selected_backend = option.backend;
        configuration_.selected_device_id = option.device_id;
        configuration_.active_inference = std::move(*runtime);
        show_active_inference();
        apply_inference_button_.IsEnabled(false);
        note_.Visibility(Visibility::Collapsed);
    } else {
        note_.Text(L"無法套用或儲存推論裝置設定，請稍後再試。");
        note_.Visibility(Visibility::Visible);
    }
}

void SettingsWindow::update_inference_save_state() {
    if (!inference_device_ || !apply_inference_button_ || !note_) return;
    const std::int32_t selected_index = inference_device_.SelectedIndex();
    if (selected_index < 0 ||
        static_cast<std::size_t>(selected_index) >= inference_options_.size()) {
        apply_inference_button_.IsEnabled(false);
        note_.Visibility(Visibility::Collapsed);
        return;
    }

    const auto& option = inference_options_[static_cast<std::size_t>(selected_index)];
    const bool changed = option.backend != configuration_.selected_backend ||
                         option.device_id != configuration_.selected_device_id;
    apply_inference_button_.IsEnabled(changed);
    if (changed) {
        note_.Text(L"套用後立即生效並保留設定");
        note_.Visibility(Visibility::Visible);
    } else {
        note_.Visibility(Visibility::Collapsed);
    }
}

void SettingsWindow::begin_update_check() {
    if (!update_button_ || !update_status_ || !stable_update_.status ||
        !rolling_update_.status || !update_target_ || update_installer_.installing()) {
        return;
    }

    update_button_.IsEnabled(false);
    update_status_.Text(L"正在檢查更新…");
    update_status_.Visibility(Visibility::Visible);
    paint_status_tone(update_status_, UpdateStatusTone::secondary);
    for (auto* row : {&stable_update_, &rolling_update_}) {
        row->setup.reset();
        row->install.Visibility(Visibility::Collapsed);
    }

    const auto target = update_target_;
    if (!update_checker_.check_async([target](UpdateCheckResult result) {
            auto pending = std::make_unique<UpdateCheckResult>(std::move(result));
            std::lock_guard lock(target->mutex);
            if (target->window &&
                PostMessageW(target->window, update_result_message, 0,
                             reinterpret_cast<LPARAM>(pending.get()))) {
                pending.release();
            }
        })) {
        update_status_.Text(L"更新檢查已在進行中。");
    }
}

SettingsWindow::UpdateChannelRow& SettingsWindow::update_row(ReleaseChannel channel) noexcept {
    return channel == ReleaseChannel::stable ? stable_update_ : rolling_update_;
}

void SettingsWindow::show_channel_result(ChannelCheckResult result) {
    auto& row = update_row(result.channel);
    std::wstring text = result.channel == ReleaseChannel::stable ? L"穩定版" : L"滾動版";
    if (!result.latest_version.empty()) text += L"　" + result.latest_version;

    using Verdict = std::tuple<UpdateStatusTone, const wchar_t*, bool>;
    const auto [tone, verdict, installable] = [&]() -> Verdict {
        switch (result.status) {
            case UpdateCheckStatus::update_available:
                return {UpdateStatusTone::update_available, L"有新版本", true};
            case UpdateCheckStatus::up_to_date:
                return {UpdateStatusTone::success, L"已是最新", false};
            case UpdateCheckStatus::local_newer:
                return {UpdateStatusTone::information, L"目前較新", false};
            case UpdateCheckStatus::development_build:
                return {UpdateStatusTone::secondary, L"無法比較", true};
            case UpdateCheckStatus::not_published:
                return {UpdateStatusTone::secondary, L"尚未發布", false};
            case UpdateCheckStatus::failed:
            default:
                return {UpdateStatusTone::error, L"檢查失敗", false};
        }
    }();
    row.status.Text(text + L"　" + verdict);
    ToolTipService::SetToolTip(
        row.status, result.error_message.empty()
                        ? nullptr
                        : winrt::box_value(winrt::hstring(result.error_message)));
    if (installable && !result.setup_url.empty()) {
        row.setup = SetupAsset{
            std::move(result.setup_url), std::move(result.setup_sha256), result.setup_size};
        row.install.Visibility(Visibility::Visible);
    }
    paint_status_tone(row.status, tone);
}

void SettingsWindow::apply_update_result(UpdateCheckResult result) {
    const auto install_after_check = std::exchange(install_after_check_, std::nullopt);
    if (!update_button_ || !update_status_ || !stable_update_.status ||
        !rolling_update_.status || update_installer_.installing()) {
        return;
    }

    update_button_.IsEnabled(true);
    update_status_.Visibility(Visibility::Collapsed);
    show_channel_result(std::move(result.stable));
    show_channel_result(std::move(result.rolling));

    if (install_after_check && update_row(*install_after_check).setup) {
        start_update_download(*install_after_check);
    }
}

void SettingsWindow::begin_update_install(ReleaseChannel channel) {
    if (!update_row(channel).setup || !update_target_ || update_installer_.installing()) return;

    install_after_check_ = channel;
    begin_update_check();
}

void SettingsWindow::set_update_controls_enabled(bool enabled) {
    update_button_.IsEnabled(enabled);
    stable_update_.install.IsEnabled(enabled);
    rolling_update_.install.IsEnabled(enabled);
}

void SettingsWindow::start_update_download(ReleaseChannel channel) {
    const auto& setup = update_row(channel).setup;
    if (!setup || !update_target_) return;

    set_update_controls_enabled(false);
    update_status_.Text(L"正在下載更新…");
    update_status_.Visibility(Visibility::Visible);
    paint_status_tone(update_status_, UpdateStatusTone::secondary);

    const auto target = update_target_;
    if (!update_installer_.install_async(*setup, [target](UpdateInstallEvent event) {
            auto pending = std::make_unique<UpdateInstallEvent>(std::move(event));
            std::lock_guard lock(target->mutex);
            if (target->window &&
                PostMessageW(target->window, update_install_message, 0,
                             reinterpret_cast<LPARAM>(pending.get()))) {
                pending.release();
            }
        })) {
        update_status_.Text(L"更新已在進行中。");
    }
}

void SettingsWindow::apply_update_install_event(UpdateInstallEvent event) {
    if (!update_status_) return;
    switch (event.stage) {
        case UpdateInstallStage::downloading:
            update_status_.Text(L"正在下載更新：" +
                std::to_wstring(event.received * 100 / event.total) + L"%");
            break;
        case UpdateInstallStage::launching:
            update_status_.Text(L"下載完成，正在等待 Windows 授權…");
            break;
        case UpdateInstallStage::launched:
            update_status_.Text(L"更新程式已在背景執行；若其他程式仍占用輸入法檔案，可能需要重新啟動 Windows。");
            paint_status_tone(update_status_, UpdateStatusTone::information);
            break;
        case UpdateInstallStage::failed:
            update_status_.Text(L"更新失敗：" + event.error);
            paint_status_tone(update_status_, UpdateStatusTone::error);
            set_update_controls_enabled(true);
            break;
    }
}

void SettingsWindow::deactivate_update_target() noexcept {
    if (!update_target_) {
        return;
    }
    std::lock_guard lock(update_target_->mutex);
    update_target_->window = nullptr;
}

void SettingsWindow::discard_pending_update_results() noexcept {
    if (!window_) {
        return;
    }
    MSG message{};
    while (PeekMessageW(&message, window_, update_result_message, update_result_message, PM_REMOVE)) {
        delete reinterpret_cast<UpdateCheckResult*>(message.lParam);
    }
    while (PeekMessageW(&message, window_, update_install_message, update_install_message, PM_REMOVE)) {
        delete reinterpret_cast<UpdateInstallEvent*>(message.lParam);
    }
}

void SettingsWindow::resize_island() const noexcept {
    if (!window_ || !island_window_) {
        return;
    }
    RECT client{};
    GetClientRect(window_, &client);
    try {
        xaml_source_.SiteBridge().MoveAndResize({
            0, 0, client.right - client.left, client.bottom - client.top});
        xaml_source_.SiteBridge().Show();
    } catch (...) {
        OutputDebugStringW(L"[settings-ui] unable to resize WinUI island\n");
    }
}

void SettingsWindow::update_theme() {
    if (!window_) {
        return;
    }

    try {
        dark_theme_ = system_uses_dark_theme();
    } catch (...) {
        // Keep the last successfully detected theme if UISettings is temporarily unavailable.
    }

    const BOOL dark = dark_theme_ ? TRUE : FALSE;
    DwmSetWindowAttribute(window_, 20, &dark, sizeof(dark));

    if (shell_) {
        shell_.RequestedTheme(dark_theme_ ? ElementTheme::Dark : ElementTheme::Light);
    }
}

void SettingsWindow::paint_status_tone(const TextBlock& status, UpdateStatusTone tone) {
    if (!status) {
        return;
    }

    const wchar_t* style = [tone] {
        switch (tone) {
            case UpdateStatusTone::update_available: return L"SettingsUpdateAvailableStyle";
            case UpdateStatusTone::success: return L"SettingsSuccessStyle";
            case UpdateStatusTone::information: return L"SettingsInformationStyle";
            case UpdateStatusTone::error: return L"SettingsErrorStyle";
            case UpdateStatusTone::secondary:
            default: return L"SettingsCaptionStyle";
        }
    }();
    status.Style(settings_style(style));
}

void SettingsWindow::close_xaml() noexcept {
    if (history_picker_new_export_ && configuration_.actions.prepare_model &&
        !history_picker_prepared_model_path_.empty()) {
        configuration_.actions.prepare_model(
            std::filesystem::path(history_picker_prepared_model_path_), ModelPreparation::discard);
    }
    history_picker_prepared_model_path_.clear();
    history_picker_new_export_ = false;
    if (lora_dialog_timer_) {
        lora_dialog_timer_.Stop();
        lora_dialog_timer_ = nullptr;
    }
    // Detach the visual tree while both the source and its manager are alive.
    // The host closes this method again from WM_DESTROY, so keep it idempotent.
    if (xaml_source_) {
        try {
            xaml_source_.Content(nullptr);
        } catch (...) {
        }
    }
    island_window_ = nullptr;
    model_path_ = nullptr;
    model_history_button_ = nullptr;
    browse_model_button_ = nullptr;
    default_model_button_ = nullptr;
    save_model_button_ = nullptr;
    model_note_ = nullptr;
    active_device_ = nullptr;
    active_device_tooltip_ = nullptr;
    inference_device_ = nullptr;
    apply_inference_button_ = nullptr;
    update_button_ = nullptr;
    update_status_ = nullptr;
    stable_update_ = {};
    rolling_update_ = {};
    note_ = nullptr;
    custom_name_rows_.clear();
    custom_names_panel_ = nullptr;
    add_custom_name_button_ = nullptr;
    save_custom_names_button_ = nullptr;
    custom_names_note_ = nullptr;
    pending_summary_ = nullptr;
    encrypted_recording_ = nullptr;
    history_picker_overlay_ = nullptr;
    history_picker_tree_ = nullptr;
    history_picker_graph_view_ = nullptr;
    history_picker_anchor_ = nullptr;
    history_picker_prepare_button_ = nullptr;
    history_picker_close_button_ = nullptr;
    history_picker_progress_ = nullptr;
    history_picker_status_ = nullptr;
    history_picker_apply_button_ = nullptr;
    shell_ = nullptr;
    lora_dialog_open_ = false;
    close_lora_dialog_ = {};
    lora_note_ = nullptr;
    if (xaml_source_) {
        try {
            xaml_source_.Close();
        } catch (...) {
        }
        xaml_source_ = nullptr;
    }
}

}  // namespace llavon::settings
