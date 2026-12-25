#include "service/gguf_vocabulary.hpp"

#include <rfl/json.hpp>

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

struct GgufVocabulary {
    std::vector<std::string> tokens;
    std::vector<std::int32_t> token_types;
    bool add_bos_token;
};

std::filesystem::path temporary_path(std::wstring_view name) {
    return std::filesystem::temp_directory_path() /
        (std::wstring(name) + L"-" + std::to_wstring(GetCurrentProcessId()) + L".json");
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

int converts_model_tokenizer() {
    const auto output = temporary_path(L"llavon-gguf-vocabulary");
    llavon::service::write_gguf_vocabulary(LLAVON_TEST_TOKENIZER, output);
    const auto vocabulary = rfl::json::read<GgufVocabulary>(read_file(output));
    std::filesystem::remove(output);
    if (!vocabulary) return 1;
    const auto& tokens = vocabulary->tokens;
    const auto& types = vocabulary->token_types;
    if (tokens.size() != 32768 || types.size() != tokens.size()) return 2;
    if (vocabulary->add_bos_token) return 3;
    if (tokens[0] != "<PAD>" || types[0] != 3 || tokens[3] != "<UNK>" || types[3] != 3) return 4;
    if (tokens[5] != "<SEP_01>" || types[5] != 4) return 5;
    if (tokens[13431] != "<SYL:ㄚ>" || types[13431] != 1) return 6;
    if (tokens[16500] != "<0x61>" || types[16500] != 6) return 7;
    if (tokens[16673] != "<MERGE:f09f>" || types[16673] != 1) return 8;
    if (tokens[21273] != "<MERGE:efbfbd>") return 9;
    if (tokens[20000] != "stern") return 10;
    if (std::unordered_set<std::string>(tokens.begin(), tokens.end()).size() != tokens.size())
        return 11;
    const auto count = [&](std::int32_t type) { return std::ranges::count(types, type); };
    if (count(3) != 4 || count(4) != 428 || count(6) != 256 || count(1) != 32080) return 12;
    return 0;
}

int rejects_noncontiguous_ids() {
    const auto input = temporary_path(L"llavon-gguf-tokenizer");
    const auto output = temporary_path(L"llavon-gguf-vocabulary-invalid");
    std::ofstream(input, std::ios::binary)
        << R"({"tokens":[{"id":0,"text":"<PAD>","kind":"special"},)"
           R"({"id":2,"text":"a","kind":"character"}]})";
    int result = 21;
    try {
        llavon::service::write_gguf_vocabulary(input, output);
    } catch (const std::runtime_error&) {
        result = 0;
    }
    std::filesystem::remove(input);
    std::filesystem::remove(output);
    return result;
}

}  // namespace

int main() {
    if (const auto result = converts_model_tokenizer(); result != 0) return result;
    return rejects_noncontiguous_ids();
}
