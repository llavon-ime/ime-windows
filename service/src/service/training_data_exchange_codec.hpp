#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace llavon::ime::core { class EncodingTables; }

namespace llavon::service::training_exchange {

inline constexpr std::size_t maximum_document_bytes = 64 * 1024 * 1024;
inline constexpr std::size_t maximum_records = 100'000;

struct Padding {
    std::optional<std::string> syllable;
    std::optional<int> tone;
    std::optional<std::string> literal;
    std::optional<std::string> rawReading;
};

struct Content {
    std::string context;
    std::string answer;
    std::vector<Padding> padding;
    bool revice;
};

struct Record {
    std::string event_id;
    std::string version;
    std::string action;
    Content content;
};

struct Document {
    int format_version;
    std::string source_id;
    std::string export_id;
    std::vector<Record> records;
};

Document parse_document(std::string_view json);
std::vector<Padding> parse_padding(std::string_view json);
// Returns an empty string on success, otherwise a text-free field diagnostic.
std::string validate_modification(const Content& content,
                                  const ime::core::EncodingTables& tables);
std::string display_reading(const std::vector<Padding>& padding);
std::string digest(std::string_view value, std::span<const unsigned char> key = {});
std::string random_id();
bool valid_digest(std::string_view value);

}  // namespace llavon::service::training_exchange
