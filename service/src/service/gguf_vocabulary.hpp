#pragma once

#include <filesystem>

namespace llavon::service {

void write_gguf_vocabulary(const std::filesystem::path& tokenizer_path,
                           const std::filesystem::path& destination);

}  // namespace llavon::service
