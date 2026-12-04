#include "service/model_startup.hpp"
#include "service/startup_error.hpp"

#include <ime-core/logger.hpp>

#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
namespace core = llavon::ime::core;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void policy() {
    core::CoreConfig config;
    config.model_path = "legacy.gguf";
    int calls = 0;
    const auto result = llavon::service::load_current_model(config, "current.gguf",
        [&](const auto& selected) {
            ++calls;
            if (selected.model_path == "legacy.gguf") throw core::ModelVocabularyMismatch(18548, 32768);
            require(config.model_path == "legacy.gguf", "replacement committed before successful load");
            return std::make_unique<int>(42);
        });
    require(*result == 42 && calls == 2 && config.model_path == "current.gguf", "legacy recovery failed");
    calls = 0;
    (void)llavon::service::load_current_model(config, "current.gguf", [&](const auto&) { ++calls; return 1; });
    require(calls == 1, "compatible model was loaded again");

    config.model_path = "custom.gguf";
    (void)llavon::service::load_current_model(config, "current.gguf", [](const auto&) { return 1; });
    require(config.model_path == "custom.gguf", "compatible custom model was replaced");
    calls = 0;
    bool propagated = false;
    try {
        (void)llavon::service::load_current_model(config, "current.gguf", [&](const auto&) -> int {
            ++calls;
            throw std::runtime_error("driver failure");
        });
    } catch (const std::runtime_error& error) { propagated = std::string_view(error.what()) == "driver failure"; }
    require(propagated && calls == 1 && config.model_path == "custom.gguf", "unrelated error was hidden");

    calls = 0;
    propagated = false;
    try {
        (void)llavon::service::load_current_model(config, "current.gguf", [&](const auto&) -> int {
            if (++calls == 1) throw core::ModelVocabularyMismatch(18548, 32768);
            throw std::runtime_error("replacement missing");
        });
    } catch (const std::runtime_error& error) { propagated = std::string_view(error.what()) == "replacement missing"; }
    require(propagated && calls == 2 && config.model_path == "custom.gguf", "failed replacement changed selection");
    config.model_path = "current.gguf";
    calls = 0;
    try {
        (void)llavon::service::load_current_model(config, "current.gguf", [&](const auto&) -> int {
            ++calls;
            throw core::ModelVocabularyMismatch(18548, 32768);
        });
        throw std::runtime_error("invalid default accepted");
    } catch (const core::ModelVocabularyMismatch& error) {
        require(error.model_tokens() == 18548 && error.tokenizer_tokens() == 32768 && calls == 1,
            "incompatible default retried itself");
    }
    const auto message = llavon::service::startup_error_text("load failed", L"C:\\模型\\model.gguf");
    require(message.find(L"load failed") != message.npos && message.find(L"模型\\model.gguf") != message.npos,
        "error window omitted model or failure reason");
    require(!llavon::service::startup_error_text(std::string_view("\xff", 1), {}).empty(),
        "invalid UTF-8 prevented error display");
}

class QuietLogger final : public core::Logger {
public:
    using Logger::log;
    void log(std::string) noexcept override {}
    void log(MessageFactory) noexcept override {}
};

void models(const char* old_model, const char* current_model, const char* tables) {
    core::CoreConfig config;
    config.model_path = old_model;
    config.tables_dir = tables;
    config.gpu_layers = 0;
    config.inference_device.backend = core::InferenceBackend::cpu;
    config.logger = std::make_shared<QuietLogger>();
    const auto model = llavon::service::load_current_model(config, current_model,
        [](const auto& selected) { return std::make_unique<core::Core>(selected); });
    require(config.model_path == current_model, "real legacy model was not replaced");
    const auto session = model->create_session();
    const auto prediction = session->predict(u"", {{.bopomofo = u"ㄋㄧˇ"}});
    require(prediction.size() == 1 && !prediction.front().candidates.empty(), "replacement model cannot predict");
}
} // namespace

int main(int argc, char** argv) {
    try {
        policy();
        if (argc == 5 && std::string_view(argv[1]) == "--models") models(argv[2], argv[3], argv[4]);
        else if (argc != 1) throw std::invalid_argument("invalid test arguments");
        std::cout << "[ok] startup model recovery and error reporting\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << "[FAIL] " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
