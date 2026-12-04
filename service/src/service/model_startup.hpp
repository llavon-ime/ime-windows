#pragma once

#include <ime-core/core.hpp>

#include <filesystem>
#include <utility>

namespace llavon::service {

// Commit the path change only after the installed replacement has loaded.
// Other failures (I/O, driver, corrupt files) retain their original diagnostics.
template <typename Load>
auto load_current_model(llavon::ime::core::CoreConfig& config,
    const std::filesystem::path& installed_model, Load&& load) {
    try {
        return load(std::as_const(config));
    } catch (const llavon::ime::core::ModelVocabularyMismatch&) {
        if (installed_model.empty() || config.model_path == installed_model) throw;
        auto replacement = config;
        replacement.model_path = installed_model;
        auto result = load(std::as_const(replacement));
        config.model_path = std::move(replacement.model_path);
        return result;
    }
}

} // namespace llavon::service
