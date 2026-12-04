#pragma once

#include <ime-core/core.hpp>

#include <algorithm>
#include <iterator>
#include <span>

namespace llavon::service {

inline void apply_pronoun_variant_preference(
    std::span<ime::core::Prediction> predictions) {
    for (auto& prediction : predictions) {
        auto& candidates = prediction.candidates;
        const auto preferred = std::ranges::find_if(candidates, [](const auto& candidate) {
            const auto character = candidate.first;
            return character != U'她' && character != U'它' && character != U'牠';
        });
        if (preferred != candidates.end()) {
            // Promote only the best alternative. Preserve every other relative
            // rank and probability, including the original model top candidate.
            std::rotate(candidates.begin(), preferred, std::next(preferred));
        }
    }
}

}  // namespace llavon::service
