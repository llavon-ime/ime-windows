#include "gguf_vocabulary.hpp"

#include <rfl/json.hpp>

#include <cstdint>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace llavon::service {
namespace {

struct TokenizerToken {
    std::int64_t id;
    std::string text;
    std::string kind;
    std::optional<std::string> hex;
};

struct TokenizerVocabulary {
    std::vector<TokenizerToken> tokens;
};

struct GgufVocabulary {
    std::vector<std::string> tokens;
    std::vector<std::int32_t> token_types;
    bool add_bos_token;
};

enum class TokenKind { special, character, reserved, syllable, byte, merge };

enum class GgufTokenType : std::int32_t {
    normal = 1,
    control = 3,
    user_defined = 4,
    byte = 6,
};

TokenKind token_kind(std::string_view kind) {
    if (kind == "special") return TokenKind::special;
    if (kind == "character") return TokenKind::character;
    if (kind == "reserved") return TokenKind::reserved;
    if (kind == "syllable") return TokenKind::syllable;
    if (kind == "byte") return TokenKind::byte;
    if (kind == "merge") return TokenKind::merge;
    throw std::runtime_error("tokenizer contains an unknown token kind");
}

bool is_control_token(std::string_view text) {
    return text == "<PAD>" || text == "<BOS>" || text == "<EOS>" || text == "<UNK>";
}

std::string gguf_text(const TokenizerToken& token, TokenKind kind) {
    constexpr std::string_view replacement_character = "\xEF\xBF\xBD";
    switch (kind) {
    case TokenKind::syllable:
        return "<SYL:" + token.text + ">";
    case TokenKind::merge:
        if (token.text.find(replacement_character) == std::string::npos) return token.text;
        if (!token.hex || token.hex->empty())
            throw std::runtime_error("tokenizer merge token has no byte representation");
        return "<MERGE:" + *token.hex + ">";
    case TokenKind::special:
    case TokenKind::character:
    case TokenKind::reserved:
    case TokenKind::byte:
        return token.text;
    }
    throw std::logic_error("unhandled token kind");
}

GgufTokenType gguf_type(const TokenizerToken& token, TokenKind kind) {
    switch (kind) {
    case TokenKind::special:
        return is_control_token(token.text) ? GgufTokenType::control : GgufTokenType::user_defined;
    case TokenKind::reserved:
        return GgufTokenType::user_defined;
    case TokenKind::byte:
        return GgufTokenType::byte;
    case TokenKind::character:
    case TokenKind::syllable:
    case TokenKind::merge:
        return GgufTokenType::normal;
    }
    throw std::logic_error("unhandled token kind");
}

}  // namespace

void write_gguf_vocabulary(const std::filesystem::path& tokenizer_path,
                           const std::filesystem::path& destination) {
    std::ifstream input(tokenizer_path, std::ios::binary);
    if (!input) throw std::runtime_error("unable to open model tokenizer");
    const std::string body{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    const auto tokenizer = rfl::json::read<TokenizerVocabulary>(body).value();
    if (tokenizer.tokens.empty()) throw std::runtime_error("model tokenizer has no tokens");

    GgufVocabulary vocabulary{.add_bos_token = false};
    vocabulary.tokens.reserve(tokenizer.tokens.size());
    vocabulary.token_types.reserve(tokenizer.tokens.size());
    for (std::size_t index = 0; index < tokenizer.tokens.size(); ++index) {
        const auto& token = tokenizer.tokens[index];
        if (token.id != static_cast<std::int64_t>(index))
            throw std::runtime_error("model tokenizer IDs are not contiguous");
        const auto kind = token_kind(token.kind);
        vocabulary.tokens.push_back(gguf_text(token, kind));
        vocabulary.token_types.push_back(static_cast<std::int32_t>(gguf_type(token, kind)));
    }

    std::ofstream output(destination, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("unable to create GGUF vocabulary");
    output << rfl::json::write(vocabulary);
    output.flush();
    if (!output) throw std::runtime_error("unable to write GGUF vocabulary");
}

}  // namespace llavon::service
