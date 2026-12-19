#include "service/user_settings_codec.hpp"
#include "service/prediction_ranking.hpp"

#include <cstdio>
#include <stdexcept>

namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void test_pronoun_variant_ranking() {
    using llavon::ime::core::Prediction;
    using llavon::service::apply_pronoun_variant_preference;
    for (const auto character : {U'她', U'它', U'牠'}) {
        std::vector<Prediction> predictions{
            {.candidates = {{character, 0.7F}, {U'他', 0.2F}, {U'塔', 0.1F}}}};
        apply_pronoun_variant_preference(predictions);
        const Prediction expected{
            .candidates = {{U'他', 0.2F}, {character, 0.7F}, {U'塔', 0.1F}}};
        require(predictions.front().candidates == expected.candidates,
                "pronoun preference changed remaining order or probabilities");
    }
    std::vector<Prediction> predictions{
        {.candidates = {}},
        {.candidates = {{U'她', 0.5F}, {U'它', 0.3F}, {U'牠', 0.2F}}},
        {.candidates = {{U'他', 0.5F}, {U'她', 0.3F}, {U'塔', 0.2F}}},
        {.candidates = {{U'她', 0.4F}, {U'它', 0.3F}, {U'他', 0.2F}, {U'牠', 0.1F}}}};
    auto expected = predictions;
    expected.back().candidates = {{U'他', 0.2F}, {U'她', 0.4F}, {U'它', 0.3F}, {U'牠', 0.1F}};
    apply_pronoun_variant_preference(predictions);
    for (std::size_t index = 0; index < predictions.size(); ++index)
        require(predictions[index].candidates == expected[index].candidates,
                "pronoun preference did not stably promote the best alternative");
}
}  // namespace

int main() {
    try {
        test_pronoun_variant_ranking();
        using namespace llavon::service;
        UserSettings settings;
        settings.immediate_conversion_enabled = true;
        settings.prefer_non_pronoun_variants = true;
        settings.short_term_memory_enabled = true;
        settings.shift_space_width_toggle_enabled = true;
        settings.gpu_boost_enabled = false;
        settings.model_path = "model.gguf";
        settings.custom_names = {{U"小明", {u"ㄒㄧㄠˇ", u"ㄇㄧㄥˊ"}}};
        settings.taskbar_icon_color = TaskbarIconColor::white;
        auto restored = user_settings_codec::decode(user_settings_codec::encode(settings));
        require(restored && restored->immediate_conversion_enabled,
                "enabled prediction display setting did not round trip");
        require(restored->prefer_non_pronoun_variants,
                "enabled pronoun variant preference did not round trip");
        require(restored->short_term_memory_enabled,
                "enabled short-term memory did not round trip");
        require(restored->shift_space_width_toggle_enabled && !restored->gpu_boost_enabled &&
                    restored->model_path == settings.model_path &&
                    restored->custom_names == settings.custom_names &&
                    restored->taskbar_icon_color == TaskbarIconColor::white,
                "prediction display setting changed unrelated settings");
        restored->immediate_conversion_enabled = false;
        restored->prefer_non_pronoun_variants = false;
        const auto disabled = user_settings_codec::decode(user_settings_codec::encode(*restored));
        require(disabled && !disabled->immediate_conversion_enabled,
                "disabled prediction display setting did not round trip");
        require(!disabled->prefer_non_pronoun_variants,
                "disabled pronoun variant preference did not round trip");
        const auto legacy = user_settings_codec::decode(R"({"schema":1})");
        require(legacy && legacy->taskbar_icon_color == TaskbarIconColor::system,
                "missing taskbar icon color did not default to system");
        require(!legacy->prefer_non_pronoun_variants,
                "missing pronoun variant preference did not default to disabled");
        require(!legacy->short_term_memory_enabled,
                "missing short-term memory did not default to disabled");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
