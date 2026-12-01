#include "training_data_exchange_codec.hpp"
#include "commit_crypto.hpp"

#include <ime-core/encoding_tables.hpp>
#include <yyjson.h>
#include <utf8/cpp20.h>

#include <algorithm>
#include <array>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace llavon::service::training_exchange {
namespace {

constexpr std::size_t maximum_text_bytes = 256 * 1024;
constexpr std::size_t maximum_padding = 4096;
using JsonDocument = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;

[[noreturn]] void invalid(std::string_view field) {
    throw std::invalid_argument("invalid training exchange JSON: " + std::string(field));
}

JsonDocument parse(std::string_view json) {
    if (json.empty() || json.size() > maximum_document_bytes) invalid("document size");
    yyjson_read_err error{};
    JsonDocument doc(yyjson_read_opts(const_cast<char*>(json.data()), json.size(),
                                    0, nullptr, &error), yyjson_doc_free);
    if (!doc) invalid("syntax or UTF-8");
    return doc;
}

std::string_view key_text(yyjson_val* value) {
    return {yyjson_get_str(value), yyjson_get_len(value)};
}

// Reject unknown and duplicate keys explicitly. Object-to-map conversion would
// silently collapse duplicates, including contradictory action/ID fields.
void object(yyjson_val* value, std::initializer_list<std::string_view> allowed,
            std::initializer_list<std::string_view> required) {
    if (!yyjson_is_obj(value)) invalid("expected object");
    std::unordered_set<std::string_view> seen;
    auto iterator = yyjson_obj_iter_with(value);
    while (auto* key = yyjson_obj_iter_next(&iterator)) {
        const auto name = key_text(key);
        if (std::ranges::find(allowed, name) == allowed.end() || !seen.insert(name).second) {
            invalid("unknown or duplicate field");
        }
    }
    for (const auto name : required) {
        if (!seen.contains(name)) invalid("missing required field");
    }
}

std::string text(yyjson_val* value, std::size_t maximum = maximum_text_bytes) {
    if (!yyjson_is_str(value) || yyjson_get_len(value) > maximum) invalid("string field");
    const auto result = key_text(value);
    if (result.find('\0') != std::string_view::npos) invalid("embedded NUL");
    return std::string(result);
}

std::vector<Padding> padding_array(yyjson_val* value) {
    if (!yyjson_is_arr(value) || yyjson_arr_size(value) > maximum_padding) invalid("padding array");
    std::vector<Padding> result;
    result.reserve(yyjson_arr_size(value));
    auto iterator = yyjson_arr_iter_with(value);
    while (auto* entry = yyjson_arr_iter_next(&iterator)) {
        object(entry, {"syllable", "tone", "literal", "rawReading"}, {});
        Padding padding;
        if (auto* syllable = yyjson_obj_get(entry, "syllable")) padding.syllable = text(syllable, 32);
        if (auto* tone = yyjson_obj_get(entry, "tone")) {
            if (!yyjson_is_int(tone) || yyjson_get_sint(tone) < 1 || yyjson_get_sint(tone) > 5) {
                invalid("padding.tone must be an integer from 1 to 5");
            }
            padding.tone = yyjson_get_int(tone);
        }
        if (auto* literal = yyjson_obj_get(entry, "literal")) padding.literal = text(literal);
        if (auto* raw = yyjson_obj_get(entry, "rawReading")) padding.rawReading = text(raw, 32);
        const bool reading = padding.syllable.has_value() && padding.tone.has_value();
        const int kinds = static_cast<int>(reading) + static_cast<int>(padding.literal.has_value()) +
                          static_cast<int>(padding.rawReading.has_value());
        if (padding.syllable.has_value() != padding.tone.has_value() || kinds != 1) {
            invalid("padding must contain exactly one of syllable+tone, literal, rawReading");
        }
        result.push_back(std::move(padding));
    }
    return result;
}

std::string with_tone(const Padding& entry) {
    static constexpr std::array<std::string_view, 5> tones{" ", "ˊ", "ˇ", "ˋ", "˙"};
    return *entry.syllable + std::string(tones.at(static_cast<std::size_t>(*entry.tone - 1)));
}

}  // namespace

Document parse_document(std::string_view json) {
    auto doc = parse(json);
    auto* root = yyjson_doc_get_root(doc.get());
    object(root, {"format_version", "source_id", "export_id", "records"},
                 {"format_version", "source_id", "export_id", "records"});
    auto* version = yyjson_obj_get(root, "format_version");
    if (!yyjson_is_int(version) || yyjson_get_sint(version) != 1) invalid("unsupported format_version");
    Document result{.format_version = 1,
                    .source_id = text(yyjson_obj_get(root, "source_id"), 64),
                    .export_id = text(yyjson_obj_get(root, "export_id"), 64)};
    if (!valid_digest(result.source_id) || !valid_digest(result.export_id)) invalid("source/export identity");
    auto* records = yyjson_obj_get(root, "records");
    if (!yyjson_is_arr(records) || yyjson_arr_size(records) > maximum_records) invalid("records array");
    std::unordered_set<std::string> ids;
    result.records.reserve(yyjson_arr_size(records));
    auto iterator = yyjson_arr_iter_with(records);
    while (auto* entry = yyjson_arr_iter_next(&iterator)) {
        object(entry, {"event_id", "version", "action", "content"},
                      {"event_id", "version", "action", "content"});
        Record record{.event_id = text(yyjson_obj_get(entry, "event_id"), 512),
                      .version = text(yyjson_obj_get(entry, "version"), 64),
                      .action = text(yyjson_obj_get(entry, "action"), 16)};
        if (record.event_id.empty() || !ids.insert(record.event_id).second) invalid("empty or duplicate event_id");
        if (!valid_digest(record.version)) invalid("record version");
        if (record.action != "keep" && record.action != "modify" && record.action != "delete") invalid("action");
        auto* content = yyjson_obj_get(entry, "content");
        object(content, {"context", "answer", "padding", "revice"},
                        {"context", "answer", "padding", "revice"});
        auto* revice = yyjson_obj_get(content, "revice");
        if (!yyjson_is_bool(revice)) invalid("content.revice must be boolean");
        record.content = Content{
            .context = text(yyjson_obj_get(content, "context")),
            .answer = text(yyjson_obj_get(content, "answer")),
            .padding = padding_array(yyjson_obj_get(content, "padding")),
            .revice = yyjson_get_bool(revice)};
        result.records.push_back(std::move(record));
    }
    return result;
}

std::vector<Padding> parse_padding(std::string_view json) {
    auto doc = parse(json);
    return padding_array(yyjson_doc_get_root(doc.get()));
}

std::string validate_modification(const Content& content, const ime::core::EncodingTables& tables) {
    const auto answer = utf8::utf8to32(content.answer);
    if (answer.empty() || answer.size() != content.padding.size()) {
        return "answer Unicode scalar count must equal padding length and be nonzero";
    }
    bool trainable = false;
    std::vector<ime::core::PaddingEntry> core_padding;
    for (std::size_t index = 0; index < answer.size(); ++index) {
        const auto& entry = content.padding[index];
        if (entry.literal) {
            const auto literal = utf8::utf8to32(*entry.literal);
            if (literal.size() != 1 || literal.front() != answer[index]) {
                return "padding.literal must match the corresponding answer Unicode scalar";
            }
            core_padding.push_back({.chosen = true, .chosen_char = answer[index]});
        } else if (entry.rawReading) {
            return "modified records must not contain incomplete rawReading";
        } else {
            const auto syllable = utf8::utf8to32(*entry.syllable);
            if (syllable.empty() || syllable.size() > 3 ||
                !std::ranges::all_of(syllable, [](char32_t c) { return c >= U'ㄅ' && c <= U'ㄩ'; })) {
                return "padding.syllable must contain one to three Bopomofo characters";
            }
            const auto reading = utf8::utf8to16(with_tone(entry));
            const auto candidates = tables.candidates_for_reading(reading);
            std::unordered_set<std::int64_t> seen_tokens;
            bool matches = false;
            // Match the dataset builder's deduplication by token ID.
            for (const auto& [character, token] : candidates) {
                if (seen_tokens.insert(token).second && character == answer[index]) matches = true;
            }
            if (!matches) return "answer character is not a tokenized candidate for its reading";
            core_padding.push_back({.bopomofo = reading});
            trainable = true;
        }
    }
    if (!trainable) return "modified record must have at least one trainable reading";
    try {
        (void)tables.tokenize(utf8::utf8to16(content.context), core_padding);
    } catch (const std::logic_error&) {
        return "context/padding cannot be tokenized by the current tables";
    }
    return {};
}

std::string display_reading(const std::vector<Padding>& padding) {
    std::string result;
    for (const auto& entry : padding) {
        if (!result.empty()) result += ' ';
        result += entry.syllable ? with_tone(entry) : entry.literal ? *entry.literal : *entry.rawReading;
    }
    return result;
}

std::string digest(std::string_view value, std::span<const unsigned char> key) {
    commit_crypto::initialize();
    std::array<unsigned char, crypto_generichash_BYTES> hash{};
    if (crypto_generichash(hash.data(), hash.size(),
                          reinterpret_cast<const unsigned char*>(value.data()), value.size(),
                          key.empty() ? nullptr : key.data(), key.size()) != 0) {
        throw std::runtime_error("training exchange hash failed");
    }
    return commit_crypto::hex(hash);
}

std::string random_id() {
    commit_crypto::initialize();
    std::array<unsigned char, 32> bytes{};
    randombytes_buf(bytes.data(), bytes.size());
    return commit_crypto::hex(bytes);
}

bool valid_digest(std::string_view value) {
    return value.size() == 64 && std::ranges::all_of(value, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

}  // namespace llavon::service::training_exchange
