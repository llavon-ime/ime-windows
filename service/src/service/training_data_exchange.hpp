#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace llavon::service {

enum class TrainingDataImportIssueCode {
    unknown_record,
    version_conflict,
    content_changed_without_modify,
    invalid_modification,
    already_consumed,
    record_missing,
};

struct TrainingDataImportIssue {
    std::string event_id;
    TrainingDataImportIssueCode code;
    // Diagnostics describe fields/rules and never contain conversation text.
    std::string message;
};

struct TrainingDataImportReplacement {
    std::string event_id;
    std::string replacement_event_id;
};

struct TrainingDataImportResult {
    bool applied = false;
    std::size_t kept = 0;
    std::size_t modified = 0;
    std::size_t deleted = 0;
    std::size_t already_applied = 0;
    std::size_t already_missing = 0;
    // Trained records retain the original encrypted row and receive a new ID.
    std::vector<TrainingDataImportReplacement> replacements;
    std::vector<TrainingDataImportIssue> issues;

    bool valid() const noexcept { return issues.empty(); }
};

}  // namespace llavon::service
