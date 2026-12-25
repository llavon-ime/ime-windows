#include "lora_training_manager.hpp"
#include "base_model_fingerprint.hpp"
#include "lora_process.hpp"
#include "lora_trainer_cleanup.hpp"
#include "training_data_cleanup.hpp"

#include "gguf_vocabulary.hpp"
#include "lora_dataset_builder.hpp"
#include "winrt_http.hpp"

#include <rfl/json.hpp>
#include <shlobj.h>
#include <bcrypt.h>
#include <utf8/cpp20.h>

#include <algorithm>
#include <cmath>
#include <array>
#include <map>
#include <charconv>
#include <chrono>
#include <fstream>
#include <format>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace llavon::service {
namespace {

constexpr wchar_t assets_path_environment[] = L"LLAVON_IME_LORA_ASSETS_DIR";
constexpr wchar_t trainer_path_environment[] = L"LLAVON_IME_LORA_CLI_PATH";
constexpr char trainer_commit[] = LLAVON_LORA_SUBMODULE_COMMIT;
constexpr std::int32_t trainer_api_version = 3;
constexpr wchar_t trainer_release_root[] =
    L"https://github.com/llavon-ime/lora-trainer/releases/download/";
constexpr std::string_view model_repository = lora_model_repository;
constexpr wchar_t model_repository_directory[] =
    L"tony65535--llavon-ime-v2-250m";
constexpr std::array<std::string_view, 3> model_files{
    "config.json", "tokenizer-v7.json", "model.safetensors"};
constexpr wchar_t model_tokenizer_file[] = L"tokenizer-v7.json";
constexpr wchar_t gguf_vocabulary_file[] = L"gguf-vocabulary.json";
// The trainer release ships only the CPU build; the CUDA libtorch is a
// separate runtime that the trainer itself downloads from NuGet.
constexpr std::string_view trainer_asset = "win-x64-cpu";

std::optional<std::filesystem::path> environment_path(const wchar_t* name) {
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) return std::nullopt;
    std::wstring value(required, L'\0');
    const DWORD copied = GetEnvironmentVariableW(name, value.data(), required);
    if (copied == 0 || copied >= required) return std::nullopt;
    value.resize(copied);
    return std::filesystem::path(std::move(value));
}

std::filesystem::path local_app_data_root() {
    PWSTR value = nullptr;
    const HRESULT result =
        SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &value);
    if (FAILED(result)) throw std::runtime_error("unable to resolve LocalAppData");
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(value, CoTaskMemFree);
    return std::filesystem::path(owned.get()) / L"Llavon IME";
}

// Shared by every installed trainer version, so a trainer update keeps the
// multi-gigabyte CUDA runtime as long as its libtorch version is unchanged.
std::filesystem::path cuda_runtime_root() {
    return local_app_data_root() / L"tools" / L"torch-runtimes";
}

std::filesystem::path executable_directory() {
    std::wstring value(MAX_PATH, L'\0');
    for (;;) {
        const DWORD copied = GetModuleFileNameW(nullptr, value.data(),
                                                static_cast<DWORD>(value.size()));
        if (copied == 0) throw std::runtime_error("unable to locate service executable");
        if (copied < value.size() - 1) {
            value.resize(copied);
            return std::filesystem::path(value).parent_path();
        }
        value.resize(value.size() * 2);
    }
}

std::string read_text(const std::filesystem::path& path);
std::wstring widen(std::string_view value);

std::filesystem::path trainer_executable() {
    if (auto configured = environment_path(trainer_path_environment)) return *configured;
    const auto local = local_app_data_root() / L"tools" / L"lora";
    const auto selected = read_text(local / L"current.install");
    if (!selected.empty() && selected.find("..") == std::string::npos &&
        selected.find('\\') == std::string::npos &&
        selected.find(':') == std::string::npos &&
        selected.front() != '/' &&
        std::ranges::count(selected, '/') == 1) {
        const auto candidate = local / widen(selected) / L"llavon-lora.exe";
        std::error_code ignored;
        if (std::filesystem::is_regular_file(candidate, ignored)) return candidate;
    }
    const auto adjacent = executable_directory() / L"tools" / L"lora" /
                          L"llavon-lora.exe";
    std::error_code error;
    if (std::filesystem::is_regular_file(adjacent, error)) return adjacent;

    PWSTR program_files = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, KF_FLAG_DEFAULT,
                                       nullptr, &program_files))) {
        const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(
            program_files, CoTaskMemFree);
        return std::filesystem::path(owned.get()) / L"Llavon IME" / L"tools" /
               L"lora" / L"llavon-lora.exe";
    }
    return adjacent;
}

bool valid_revision(std::string_view value) {
    return value.size() == 40 && std::ranges::all_of(value, [](char character) {
        return character >= '0' && character <= '9' ||
               character >= 'a' && character <= 'f' ||
               character >= 'A' && character <= 'F';
    });
}

std::string read_text(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return {};
    std::string value{std::istreambuf_iterator<char>(input),
                      std::istreambuf_iterator<char>()};
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n' ||
                              value.back() == ' ' || value.back() == '\t')) {
        value.pop_back();
    }
    return value;
}

std::wstring widen(std::string_view value) {
    const auto converted = utf8::utf8to16(std::string(value));
    return std::wstring(converted.begin(), converted.end());
}

std::u16string to_utf16(std::string_view value) {
    try {
        return utf8::utf8to16(std::string(value));
    } catch (...) {
        return u"LoRA process returned unreadable output";
    }
}

void throw_if_cancelled(const std::atomic_bool& cancelling) {
    if (cancelling.load(std::memory_order_acquire)) {
        throw std::runtime_error("operation cancelled");
    }
}

std::wstring real_argument(double value) {
    std::wostringstream output;
    output << std::setprecision(17) << value;
    return output.str();
}

std::wstring request_path(std::string_view revision, std::string_view filename) {
    return widen(std::string("/") + std::string(model_repository) + "/resolve/" +
                 std::string(revision) + "/" + std::string(filename) +
                 "?download=true");
}

constexpr std::size_t metadata_size_limit = 4 * 1024 * 1024;
constexpr std::wstring_view model_revision_url =
    L"https://huggingface.co/api/models/tony65535/llavon-ime-v2-250m/revision/main";

std::string run_name() {
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return std::to_string(milliseconds);
}

std::string utc_now() {
    return std::format("{:%FT%T}Z", std::chrono::floor<std::chrono::milliseconds>(
        std::chrono::system_clock::now()));
}

struct TrainingState {
    std::int64_t step;
};

struct PeftAdapterConfig {
    std::int32_t r;
    double lora_alpha;
};

struct ModelRevision {
    std::string sha;
};

struct TrainerReleaseAsset {
    std::string name;
    std::string url;
    std::string sha256;
    std::uint64_t size;
};

struct TrainerReleaseManifest {
    std::int32_t schema;
    std::string version;
    std::int32_t trainerApi;
    std::string commit;
    std::map<std::string, TrainerReleaseAsset> assets;
};

struct InstalledTrainerManifest {
    std::int32_t schema;
    std::string version;
    std::int32_t trainerApi;
    std::string commit;
    std::string backend;
};

bool valid_calver(std::string_view value);
bool valid_https(std::string_view value);
bool valid_sha256(std::string_view value);
std::string download_text(WinrtHttpTransfer& transfer, std::wstring url);

std::string parse_model_revision(const std::string& body) {
    const auto metadata = rfl::json::read<ModelRevision>(body).value();
    if (!valid_revision(metadata.sha)) {
        throw std::runtime_error("Hugging Face returned an invalid model revision");
    }
    return metadata.sha;
}

std::wstring trainer_release_url() {
    if (!valid_revision(trainer_commit))
        throw std::runtime_error("LoRA submodule commit is unavailable in this build");
    return std::wstring(trainer_release_root) + L"commit-" +
           widen(trainer_commit) + L"/latest.json";
}

TrainerReleaseManifest parse_trainer_release(const std::string& body) {
    auto manifest = rfl::json::read<TrainerReleaseManifest>(body).value();
    if (manifest.schema != 1 || manifest.trainerApi != trainer_api_version ||
        manifest.commit != trainer_commit || !valid_calver(manifest.version))
        throw std::runtime_error("LoRA release does not match the pinned submodule");
    return manifest;
}

TrainerReleaseManifest resolve_trainer_release(WinrtHttpTransfer& transfer) {
    return parse_trainer_release(download_text(transfer, trainer_release_url()));
}

bool valid_calver(std::string_view value) {
    return valid_trainer_version(value);
}

bool valid_https(std::string_view value) {
    return value.starts_with("https://");
}

bool valid_sha256(std::string_view value) {
    return value.size() == 64 && std::ranges::all_of(value, [](char c) {
        return c >= '0' && c <= '9' || c >= 'a' && c <= 'f' ||
               c >= 'A' && c <= 'F';
    });
}

bool valid_trainer_asset(const TrainerReleaseAsset& asset) {
    return valid_https(asset.url) && valid_sha256(asset.sha256) &&
           asset.size > 0 && std::string_view(asset.name).ends_with(".zip");
}

std::string download_text(WinrtHttpTransfer& transfer, std::wstring url) {
    std::string body;
    transfer.get_stream(std::move(url), [&](const std::uint8_t* bytes,
                                              std::uint32_t size,
                                              std::uint64_t, std::uint64_t) {
        if (body.size() + size > metadata_size_limit)
            throw std::runtime_error("HTTP metadata is too large");
        body.append(reinterpret_cast<const char*>(bytes), size);
    });
    return body;
}

std::string sha256_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("unable to read LoRA archive");
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        throw std::runtime_error("unable to initialize SHA-256");
    struct CloseAlgorithm {
        BCRYPT_ALG_HANDLE value;
        ~CloseAlgorithm() { BCryptCloseAlgorithmProvider(value, 0); }
    } close{algorithm};
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) < 0)
        throw std::runtime_error("unable to create SHA-256 hash");
    struct CloseHash {
        BCRYPT_HASH_HANDLE value;
        ~CloseHash() { BCryptDestroyHash(value); }
    } close_hash{hash};
    std::vector<char> buffer(1024 * 1024);
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count > 0 && BCryptHashData(hash,
                reinterpret_cast<PUCHAR>(buffer.data()),
                static_cast<ULONG>(count), 0) < 0)
            throw std::runtime_error("unable to hash LoRA archive");
    }
    if (!input.eof()) throw std::runtime_error("unable to read LoRA archive completely");
    std::array<std::uint8_t, 32> digest{};
    if (BCryptFinishHash(hash, digest.data(),
                         static_cast<ULONG>(digest.size()), 0) < 0)
        throw std::runtime_error("unable to finish LoRA archive hash");
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(64);
    for (auto byte : digest) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 15]);
    }
    return result;
}

std::filesystem::path system_tar() {
    std::wstring directory(MAX_PATH, L'\0');
    const auto length = GetSystemDirectoryW(directory.data(),
                                           static_cast<UINT>(directory.size()));
    if (length == 0 || length >= directory.size())
        throw std::runtime_error("unable to locate Windows tar.exe");
    directory.resize(length);
    return std::filesystem::path(directory) / L"tar.exe";
}

void validate_archive_listing(std::string_view listing) {
    std::istringstream lines{std::string(listing)};
    std::string entry;
    bool found = false;
    while (std::getline(lines, entry)) {
        if (!entry.empty() && entry.back() == '\r') entry.pop_back();
        if (entry.empty() || entry.front() == '/' ||
            entry.find('\\') != std::string::npos ||
            entry.find(':') != std::string::npos)
            throw std::runtime_error("LoRA archive contains an unsafe path");
        if (entry.starts_with("./")) entry.erase(0, 2);
        if (entry.empty()) continue;
        std::string_view remaining(entry);
        while (!remaining.empty()) {
            const auto separator = remaining.find('/');
            const auto part = remaining.substr(0, separator);
            if (part.empty() || part == "." || part == "..")
                throw std::runtime_error("LoRA archive contains an unsafe path");
            found = true;
            if (separator == std::string_view::npos ||
                separator + 1 == remaining.size()) break;
            remaining.remove_prefix(separator + 1);
        }
    }
    if (!found) throw std::runtime_error("LoRA archive is empty");
}

void select_trainer(const std::filesystem::path& root, std::string_view relative) {
    std::filesystem::create_directories(root);
    const auto partial = root / L"current.install.partial";
    const auto selected = root / L"current.install";
    {
        std::ofstream marker(partial, std::ios::trunc);
        marker << relative << '\n';
        marker.flush();
        if (!marker) throw std::runtime_error("unable to select installed trainer");
    }
    if (!MoveFileExW(partial.c_str(), selected.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code ignored;
        std::filesystem::remove(partial, ignored);
        throw std::runtime_error("unable to publish trainer selection");
    }
}

std::vector<std::wstring> export_gguf_arguments(
    const std::filesystem::path& model_directory,
    const std::filesystem::path& vocabulary_path,
    const std::optional<std::filesystem::path>& adapter_directory,
    const std::filesystem::path& f16_path,
    const std::filesystem::path& quantized_path) {
    write_gguf_vocabulary(model_directory / model_tokenizer_file, vocabulary_path);
    std::vector<std::wstring> arguments{
        L"export-gguf",
        L"--model-config", (model_directory / L"config.json").wstring(),
        L"--model", model_directory.wstring(),
        L"--vocab-file", vocabulary_path.wstring(),
        L"--context-length", std::to_wstring(lora_model_context_length),
        L"--outfile", f16_path.wstring(),
        L"--outtype", L"f16",
        L"--quantize", L"Q4_K_M",
        L"--quantized-outfile", quantized_path.wstring(),
        L"--force",
    };
    if (adapter_directory) {
        arguments.push_back(L"--adapter");
        arguments.push_back(adapter_directory->wstring());
    }
    return arguments;
}

std::int64_t training_steps(const std::filesystem::path& adapter_directory) {
    const auto state = rfl::json::read<TrainingState>(
        read_text(adapter_directory / L"training_state.json")).value();
    return state.step;
}

}  // namespace

LoraTrainingManager::LoraTrainingManager(
    std::shared_ptr<TrainingDataWriter> training_data,
    std::filesystem::path tables_directory)
    : training_data_(std::move(training_data)),
      tables_directory_(std::move(tables_directory)),
      assets_root_(environment_path(assets_path_environment).value_or(
          local_app_data_root() / L"training-assets")) {
    if (!training_data_) throw std::invalid_argument("training data dependency is required");
    std::string revision;
    status_.model_available = installed_model_is_complete(&revision);
    if (status_.model_available) status_.model_revision = utf8::utf8to16(revision);
    refresh_installed_trainer();
    launch(&LoraTrainingManager::register_installed_models_worker);
}

void LoraTrainingManager::register_installed_models_worker() {
    set_status(LoraOperationStage::checking_model, 0, u"正在確認基礎模型…");
    std::string revision;
    if (installed_model_is_complete(&revision)) {
        const auto directory = assets_root_ / model_repository_directory / widen(revision);
        const auto fingerprint = compute_base_model_fingerprint(directory);
        const auto output_model_path =
            assets_root_ / L"runs" / widen("base-" + fingerprint) / L"base-Q4_K_M.gguf";
        training_data_->migrate_legacy_base_model_fingerprint(fingerprint);
        training_data_->register_lora_base_model(LoraBaseModel{
            .fingerprint = fingerprint, .revision = revision,
            .output_model_path = output_model_path,
            .model_repository = std::string(model_repository)}, true);
        training_data_->set_active_base_model_fingerprint(fingerprint);
        std::lock_guard lock(status_mutex_);
        status_.model_available = true;
        status_.model_revision = utf8::utf8to16(revision);
        status_.base_model_fingerprint = fingerprint;
        status_.base_model_output_path = output_model_path.u16string();
        status_.stage = LoraOperationStage::model_ready;
        status_.message = u"基礎模型已下載";
    } else {
        set_status(LoraOperationStage::idle, 0, {});
    }
    for (const auto& run : training_data_->lora_training_history()) {
        if (!run.base_model_fingerprint.empty() && !run.base_model_revision.empty()) {
            training_data_->register_lora_base_model(LoraBaseModel{
                .fingerprint = run.base_model_fingerprint,
                .revision = run.base_model_revision,
                .output_model_path = assets_root_ / L"runs" /
                    widen("base-" + run.base_model_fingerprint) / L"base-Q4_K_M.gguf",
            });
        }
    }
    const auto known_bases = training_data_->lora_base_models();
    const auto model_root = assets_root_ / model_repository_directory;
    std::error_code scan_error;
    for (const auto& entry : std::filesystem::directory_iterator(model_root, scan_error)) {
        if (!entry.is_directory(scan_error)) continue;
        const auto candidate_revision = utf8::utf16to8(entry.path().filename().u16string());
        if (!valid_revision(candidate_revision) ||
            std::ranges::any_of(known_bases, [&](const LoraBaseModel& base) {
                return base.revision == candidate_revision;
            })) continue;
        try {
            const auto fingerprint = compute_base_model_fingerprint(entry.path());
            training_data_->register_lora_base_model(LoraBaseModel{
                .fingerprint = fingerprint, .revision = candidate_revision,
                .output_model_path = assets_root_ / L"runs" /
                    widen("base-" + fingerprint) / L"base-Q4_K_M.gguf",
                .model_repository = std::string(model_repository)});
        } catch (...) {
            // Incomplete downloads are registered after a successful publish.
        }
    }
}

void LoraTrainingManager::on_model_applied(
    const std::filesystem::path& model_path) const noexcept {
    prune_obsolete_gguf_models(model_path);
}

bool LoraTrainingManager::ensure_model_exported(
    const std::filesystem::path& model_path) {
    if (std::filesystem::is_regular_file(model_path)) return true;
    std::lock_guard operation_lock(operation_mutex_);
    if (busy_.load(std::memory_order_acquire)) return false;
    const auto history = training_data_->lora_training_history();
    const auto catalog = training_data_->lora_base_models();
    const auto selected = std::find_if(history.begin(), history.end(),
        [&](const LoraTrainingRun& run) {
            return run.output_model_path.lexically_normal() == model_path.lexically_normal();
        });
    const auto selected_base = std::find_if(history.begin(), history.end(),
        [&](const LoraTrainingRun& run) {
            return model_path.filename() == L"base-Q4_K_M.gguf" &&
                model_path.parent_path().filename() ==
                    widen("base-" + run.base_model_fingerprint);
        });
    std::optional<LoraTrainingRun> current_base;
    const auto catalog_base = std::find_if(catalog.begin(), catalog.end(),
        [&](const LoraBaseModel& base) {
            return base.output_model_path.lexically_normal() == model_path.lexically_normal();
        });
    if (selected == history.end() && selected_base == history.end() &&
        catalog_base == catalog.end() && model_path.filename() == L"base-Q4_K_M.gguf") {
        std::lock_guard lock(status_mutex_);
        const auto expected_directory = widen("base-" +
            status_.base_model_fingerprint);
        if (!status_.base_model_fingerprint.empty() &&
            model_path.parent_path().filename() == expected_directory) {
            current_base = LoraTrainingRun{
                .base_model_fingerprint = status_.base_model_fingerprint,
                .base_model_revision = utf8::utf16to8(status_.model_revision),
            };
        }
    }
    if (selected == history.end() && selected_base == history.end() &&
        catalog_base == catalog.end() && !current_base)
        return false;
    const LoraTrainingRun catalog_source = catalog_base == catalog.end()
        ? LoraTrainingRun{} : LoraTrainingRun{
            .base_model_fingerprint = catalog_base->fingerprint,
            .base_model_revision = catalog_base->revision};
    const auto& source = selected != history.end() ? *selected :
        (catalog_base != catalog.end() ? catalog_source :
         (selected_base != history.end() ? *selected_base : *current_base));
    std::error_code error;
    const auto runs_root = std::filesystem::absolute(
        assets_root_ / L"runs", error).lexically_normal();
    if (error) return false;
    const auto output = std::filesystem::absolute(
        model_path, error).lexically_normal();
    const bool base_export = selected == history.end();
    if (error || (output.filename() != L"personalized-Q4_K_M.gguf" &&
                  output.filename() != L"base-Q4_K_M.gguf") ||
        output.parent_path().parent_path() != runs_root ||
        (!base_export && source.adapter_path.lexically_normal() !=
            source.output_model_path.parent_path() / L"adapter")) {
        return false;
    }
    const auto model_directory = assets_root_ / model_repository_directory /
        widen(source.base_model_revision);
    if (compute_base_model_fingerprint(model_directory) != source.base_model_fingerprint)
        return false;
    if (!std::filesystem::is_regular_file(model_directory / L"config.json") ||
        !std::filesystem::is_regular_file(model_directory / model_tokenizer_file) ||
        !std::filesystem::is_regular_file(
            (base_export ? model_directory / L"model.safetensors" :
             source.adapter_path / L"adapter_model.safetensors"))) {
        return false;
    }
    const auto trainer = compatible_trainer();
    std::filesystem::create_directories(output.parent_path());
    const auto f16_path = output.parent_path() /
        L"restored-personalized-f16.gguf";
    const auto vocabulary_path = output.parent_path() / gguf_vocabulary_file;
    auto temporary = output;
    temporary += L".restoring";
    std::filesystem::remove(temporary, error);
    cancelling_.store(false, std::memory_order_release);
    try {
        run_process(trainer, export_gguf_arguments(model_directory, vocabulary_path,
            base_export ? std::nullopt : std::optional{source.adapter_path},
            f16_path, temporary), false);
        if (!std::filesystem::is_regular_file(temporary)) {
            throw std::runtime_error("trainer completed without restoring a GGUF model");
        }
        std::filesystem::rename(temporary, output);
        std::filesystem::remove(f16_path, error);
        std::filesystem::remove(vocabulary_path, error);
        return true;
    } catch (...) {
        std::filesystem::remove(temporary, error);
        std::filesystem::remove(f16_path, error);
        std::filesystem::remove(vocabulary_path, error);
        throw;
    }
}

bool LoraTrainingManager::discard_model_export(
    const std::filesystem::path& model_path) {
    std::lock_guard operation_lock(operation_mutex_);
    if (busy_.load(std::memory_order_acquire)) return false;
    const auto history = training_data_->lora_training_history();
    const auto catalog = training_data_->lora_base_models();
    std::error_code error;
    const auto runs_root = std::filesystem::absolute(
        assets_root_ / L"runs", error).lexically_normal();
    if (error) return false;
    const auto output = std::filesystem::absolute(model_path, error).lexically_normal();
    if (error || (output.filename() != L"personalized-Q4_K_M.gguf" &&
                  output.filename() != L"base-Q4_K_M.gguf") ||
        output.parent_path().parent_path() != runs_root) return false;
    const bool known_history = std::ranges::any_of(history, [&](const LoraTrainingRun& run) {
            return run.output_model_path.lexically_normal() == output ||
                (output.filename() == L"base-Q4_K_M.gguf" &&
                 output.parent_path().filename() == widen("base-" +
                    run.base_model_fingerprint));
        });
    const bool known_catalog = std::ranges::any_of(catalog, [&](const LoraBaseModel& base) {
        return base.output_model_path.lexically_normal() == output;
    });
    bool known_current = false;
    if (!known_history && !known_catalog && output.filename() == L"base-Q4_K_M.gguf") {
        std::lock_guard lock(status_mutex_);
        known_current = !status_.base_model_fingerprint.empty() &&
            output.parent_path().filename() ==
                widen("base-" + status_.base_model_fingerprint);
    }
    if (!known_history && !known_catalog && !known_current) return false;
    std::filesystem::remove(output, error);
    return !error;
}

void LoraTrainingManager::prune_obsolete_gguf_models(
    const std::filesystem::path& applied_model_path) const noexcept {
    try {
        const auto history = training_data_->lora_training_history();
        if (history.empty()) return;

        std::error_code error;
        const auto normalize = [&](const std::filesystem::path& path) {
            return std::filesystem::absolute(path, error).lexically_normal();
        };
        const auto runs_root = normalize(assets_root_ / L"runs");
        if (error) return;
        if (applied_model_path.empty()) return;
        const auto active = normalize(applied_model_path);
        if (error || !std::filesystem::is_regular_file(active, error)) return;

        for (const auto& run : history) {
            const auto candidate = normalize(run.output_model_path);
            if (error) break;
            if (candidate == active ||
                candidate.filename() != L"personalized-Q4_K_M.gguf" ||
                candidate.parent_path().parent_path() != runs_root) {
                continue;
            }
            std::filesystem::remove(candidate, error);
            if (error) {
                std::clog << "[SRV] unable to remove obsolete LoRA GGUF: "
                          << error.message() << '\n';
                error.clear();
            }
        }
    } catch (const std::exception& error) {
        std::clog << "[SRV] unable to prune obsolete LoRA GGUF models: "
                  << error.what() << '\n';
    }
}

LoraTrainingManager::~LoraTrainingManager() {
    cancel();
    std::lock_guard operation_lock(operation_mutex_);
    if (worker_.joinable()) worker_.join();
}

LoraOperationStatus LoraTrainingManager::status() {
    // The model may have appeared after the service was started (for example,
    // while an installer was replacing files). Keep the UI's cached status in
    // sync with the local files without requiring a network request.
    if (!busy_.load(std::memory_order_acquire)) {
        refresh_installed_trainer();
        std::string revision;
        if (installed_model_is_complete(&revision)) {
            bool identity_changed = false;
            {
                std::lock_guard lock(status_mutex_);
                identity_changed = !status_.model_available ||
                    status_.model_revision != utf8::utf8to16(revision);
            }
            if (identity_changed) {
                const auto fingerprint = compute_base_model_fingerprint(
                    assets_root_ / model_repository_directory / widen(revision));
                training_data_->migrate_legacy_base_model_fingerprint(fingerprint);
                training_data_->register_lora_base_model(LoraBaseModel{
                    .fingerprint = fingerprint, .revision = revision,
                    .output_model_path = assets_root_ / L"runs" /
                        widen("base-" + fingerprint) / L"base-Q4_K_M.gguf",
                    .model_repository = std::string(model_repository)}, true);
                training_data_->set_active_base_model_fingerprint(fingerprint);
                std::lock_guard lock(status_mutex_);
                status_.model_available = true;
                status_.model_update_available = false;
                status_.model_revision = utf8::utf8to16(revision);
                status_.base_model_fingerprint = fingerprint;
                status_.base_model_output_path = (assets_root_ / L"runs" /
                    widen("base-" + fingerprint) /
                    L"base-Q4_K_M.gguf").u16string();
            }
            std::lock_guard lock(status_mutex_);
            if (!status_.model_available) {
                status_.model_available = true;
                status_.model_update_available = false;
                status_.model_revision = utf8::utf8to16(revision);
                if (status_.stage == LoraOperationStage::idle) {
                    status_.stage = LoraOperationStage::model_ready;
                    status_.progress = 1;
                    status_.message = u"基礎模型已下載";
                }
            }
        }
    }
    std::lock_guard lock(status_mutex_);
    return status_;
}

bool LoraTrainingManager::check_updates_async() {
    return launch(&LoraTrainingManager::check_updates_worker);
}

bool LoraTrainingManager::download_model_async() {
    return launch(&LoraTrainingManager::download_model_worker);
}

bool LoraTrainingManager::install_trainer_async() {
    return launch(&LoraTrainingManager::install_trainer_worker);
}

bool LoraTrainingManager::install_cuda_runtime_async() {
    return launch(&LoraTrainingManager::install_cuda_runtime_worker);
}

bool LoraTrainingManager::remove_cuda_runtime_async() {
    return launch(&LoraTrainingManager::remove_cuda_runtime_worker);
}

void LoraTrainingManager::refresh_installed_trainer() {
    const auto executable = trainer_executable();
    std::error_code error;
    const bool exists = std::filesystem::is_regular_file(executable, error);
    std::string version;
    std::string backend;
    std::string commit;
    auto state = exists ? TrainerInstallState::outdated : TrainerInstallState::missing;
    if (exists) {
        const auto body = read_text(executable.parent_path() /
                                    L"llavon-lora-manifest.json");
        if (!body.empty()) {
            const auto parsed = rfl::json::read<InstalledTrainerManifest>(body);
            if (parsed && parsed.value().schema == 1 &&
                valid_calver(parsed.value().version)) {
                version = parsed.value().version;
                backend = parsed.value().backend;
                commit = parsed.value().commit;
                if (parsed.value().trainerApi == trainer_api_version)
                    state = TrainerInstallState::ready;
            }
        }
    }
    std::lock_guard lock(status_mutex_);
    status_.trainer_state = state;
    status_.trainer_version = to_utf16(version);
    status_.trainer_backend = to_utf16(backend);
    status_.trainer_commit = to_utf16(commit);
}

std::filesystem::path LoraTrainingManager::compatible_trainer() {
    refresh_installed_trainer();
    TrainerInstallState state;
    {
        std::lock_guard lock(status_mutex_);
        state = status_.trainer_state;
    }
    switch (state) {
    case TrainerInstallState::missing:
        throw std::runtime_error(
            "LoRA trainer is not installed; install the optional LoRA component first");
    case TrainerInstallState::outdated:
        throw std::runtime_error("LoRA 訓練器版本過舊，請先更新訓練器");
    case TrainerInstallState::ready:
        return trainer_executable();
    }
    throw std::logic_error("unhandled trainer install state");
}

bool LoraTrainingManager::start_training_async(
    std::vector<std::u16string> event_ids,
    LoraTrainingOptions options, std::string_view password) {
    if (options.strength < LoraTrainingStrength::ultra_low ||
        options.strength > LoraTrainingStrength::advanced) return false;
    if (options.strength != LoraTrainingStrength::advanced) {
        const auto strength = options.strength;
        const bool only_selected = options.only_manually_selected;
        const bool train_until_remembered = options.train_until_remembered;
        const bool only_train_incorrect = options.only_train_incorrect;
        const bool use_candidate_loss = options.use_candidate_loss;
        const bool stabilize_intruders = options.stabilize_intruders;
        const auto base_run_id = options.base_run_id;
        options = LoraTrainingOptions{};
        options.base_run_id = base_run_id;
        const auto preset = lora_training_preset(strength);
        options.strength = strength;
        options.learning_rate = preset.learning_rate;
        options.epochs = preset.epochs;
        options.only_manually_selected = only_selected;
        options.train_until_remembered = train_until_remembered;
        options.only_train_incorrect = only_train_incorrect;
        options.use_candidate_loss = use_candidate_loss;
        options.stabilize_intruders = stabilize_intruders;
    }
    if (options.train_until_remembered &&
        (options.strength == LoraTrainingStrength::ultra_low ||
         !options.only_manually_selected)) return false;
    if (options.base_run_id < 0 || options.rank <= 0 ||
        !std::isfinite(options.alpha) || options.alpha <= 0 ||
        !std::isfinite(options.dropout) || options.dropout < 0 ||
        options.dropout >= 1 || options.batch_size <= 0 ||
        options.gradient_accumulation <= 0 || options.epochs <= 0 ||
        options.max_steps == 0 || options.max_steps < -1 ||
        !std::isfinite(options.learning_rate) || options.learning_rate <= 0 ||
        !std::isfinite(options.weight_decay) || options.weight_decay < 0 ||
        options.warmup_steps < 0 || !std::isfinite(options.max_gradient_norm) ||
        options.max_gradient_norm < 0 || options.save_every < 0 ||
        options.device < 0 || options.device > 2 ||
        options.max_sequence_length <= 1 || options.target_modules.empty() ||
        (options.dtype != u"float32" && options.dtype != u"bfloat16")) {
        return false;
    }
    if (options.base_run_id != 0 &&
        (!options.base_model_fingerprint.empty() ||
         !options.base_model_revision.empty())) return false;
    if (options.base_model_fingerprint.empty() !=
            options.base_model_revision.empty() ||
        (!options.base_model_fingerprint.empty() &&
         (!valid_sha256(options.base_model_fingerprint) ||
          std::ranges::any_of(options.base_model_fingerprint, [](char c) {
              return c >= 'A' && c <= 'F';
          }) || !valid_revision(options.base_model_revision)))) return false;
    {
        std::lock_guard operation_lock(operation_mutex_);
        if (busy_.load(std::memory_order_acquire)) return false;
        if (worker_.joinable()) worker_.join();
        const auto previous = training_data_->lora_training_run(options.base_run_id);
        if (options.base_run_id != 0 && !previous) return false;
        if (previous) {
            const auto model_directory = assets_root_ / model_repository_directory /
                widen(previous->base_model_revision);
            if (previous->base_model_fingerprint.empty() ||
                compute_base_model_fingerprint(model_directory) !=
                    previous->base_model_fingerprint) return false;
            if (options.strength != LoraTrainingStrength::advanced) {
                options.rank = previous->rank;
                options.alpha = previous->alpha;
                options.dropout = previous->dropout;
                options.target_modules = previous->target_modules;
            } else if (previous->rank != options.rank ||
                       previous->alpha != options.alpha ||
                       previous->dropout != options.dropout ||
                       previous->target_modules != options.target_modules) {
                return false;
            }
        }
        if (!previous && !options.base_model_fingerprint.empty()) {
            if (!valid_sha256(options.base_model_fingerprint) ||
                !valid_revision(options.base_model_revision)) return false;
            const auto model_directory = assets_root_ / model_repository_directory /
                widen(options.base_model_revision);
            if (compute_base_model_fingerprint(model_directory) !=
                options.base_model_fingerprint) return false;
        }
        auto training_lease = training_data_->acquire_training_lease();
        auto records = training_data_->pending_records(
            event_ids, password, options.base_run_id);
        if (records.empty() || records.size() != event_ids.size()) return false;
        if (options.only_manually_selected) {
            std::erase_if(records, [](const TrainingDataRecord& record) {
                return !record.revice;
            });
            if (records.empty()) return false;
            event_ids.clear();
            event_ids.reserve(records.size());
            for (const auto& record : records) event_ids.push_back(record.event_id);
        }
        pending_records_ = std::move(records);
        pending_event_ids_ = std::move(event_ids);
        pending_base_run_ = previous;
        pending_options_ = std::move(options);
        cancelling_.store(false, std::memory_order_release);
        http_transfer_.reset();
        busy_.store(true, std::memory_order_release);
        try {
            worker_ = std::thread([this, training_lease = std::move(training_lease)] {
                (void)training_lease;
                try {
                    training_worker();
                } catch (const std::exception& error) {
                    set_failed(error);
                } catch (...) {
                    set_failed_unknown();
                }
                pending_records_.clear();
                pending_base_run_.reset();
                busy_.store(false, std::memory_order_release);
            });
        } catch (...) {
            pending_records_.clear();
            pending_base_run_.reset();
            busy_.store(false, std::memory_order_release);
            throw;
        }
    }
    return true;
}

std::size_t LoraTrainingManager::discard_plaintext_datasets() {
    std::lock_guard operation_lock(operation_mutex_);
    if (busy_.load(std::memory_order_acquire)) throw std::runtime_error("training is busy");
    return discard_plaintext_training_datasets(assets_root_ / L"runs");
}

void LoraTrainingManager::reset_conversation_data() {
    std::lock_guard operation_lock(operation_mutex_);
    if (busy_.load(std::memory_order_acquire)) throw std::runtime_error("training is busy");
    (void)discard_plaintext_training_datasets(assets_root_ / L"runs");
    training_data_->reset_conversation_data();
    pending_records_.clear();
    pending_event_ids_.clear();
}

bool LoraTrainingManager::launch(Operation operation) {
    std::lock_guard operation_lock(operation_mutex_);
    if (busy_.load(std::memory_order_acquire)) return false;
    if (worker_.joinable()) worker_.join();
    cancelling_.store(false, std::memory_order_release);
    http_transfer_.reset();
    busy_.store(true, std::memory_order_release);
    try {
        worker_ = std::thread([this, operation] {
            try {
                (this->*operation)();
            } catch (const std::exception& error) {
                set_failed(error);
            } catch (...) {
                set_failed_unknown();
            }
            busy_.store(false, std::memory_order_release);
        });
    } catch (...) {
        busy_.store(false, std::memory_order_release);
        throw;
    }
    return true;
}

void LoraTrainingManager::cancel() noexcept {
    cancelling_.store(true, std::memory_order_release);
    http_transfer_.cancel();
}

void LoraTrainingManager::set_status(LoraOperationStage stage, double progress,
                                     std::u16string message) {
    std::lock_guard lock(status_mutex_);
    status_.stage = stage;
    status_.progress = std::clamp(progress, 0.0, 1.0);
    status_.message = std::move(message);
    if (stage != LoraOperationStage::completed &&
        stage != LoraOperationStage::checking_updates &&
        stage != LoraOperationStage::checking_trainer &&
        stage != LoraOperationStage::installing_trainer)
        status_.output_model_path.clear();
}

void LoraTrainingManager::set_failed(const std::exception& error) noexcept {
    try {
        const bool cancelled = cancelling_.load(std::memory_order_acquire);
        auto message = cancelled ? std::u16string(u"操作已取消")
                                 : to_utf16(error.what());
        std::lock_guard lock(status_mutex_);
        if (status_.stage == LoraOperationStage::checking_trainer ||
            status_.stage == LoraOperationStage::installing_trainer)
            status_.trainer_message = message;
        status_.stage = cancelled ? LoraOperationStage::cancelled
                                  : LoraOperationStage::failed;
        status_.message = std::move(message);
    } catch (...) {
        set_failed_unknown();
    }
}

void LoraTrainingManager::set_failed_unknown() noexcept {
    try {
        const bool cancelled = cancelling_.load(std::memory_order_acquire);
        std::lock_guard lock(status_mutex_);
        if (status_.stage == LoraOperationStage::checking_trainer ||
            status_.stage == LoraOperationStage::installing_trainer)
            status_.trainer_message = cancelled ? u"操作已取消" : u"LoRA 訓練器發生未知錯誤";
        status_.stage = cancelled ? LoraOperationStage::cancelled
                                  : LoraOperationStage::failed;
        status_.message = cancelled ? u"操作已取消" : u"LoRA 發生未知錯誤";
    } catch (...) {
        // This is the final thread boundary. Never terminate the service while
        // attempting to publish an error to the settings UI.
    }
}

std::string LoraTrainingManager::resolve_remote_revision() {
    return parse_model_revision(
        download_text(http_transfer_, std::wstring(model_revision_url)));
}

bool LoraTrainingManager::installed_model_is_complete(std::string* revision) const {
    const std::string current = read_text(
        assets_root_ / model_repository_directory / L"current.revision");
    if (!valid_revision(current)) return false;
    const auto directory = assets_root_ / model_repository_directory / widen(current);
    std::error_code error;
    for (const auto file : model_files) {
        if (!std::filesystem::is_regular_file(directory / widen(file), error)) return false;
        error.clear();
    }
    if (revision) *revision = current;
    return true;
}

void LoraTrainingManager::check_updates_worker() {
    set_status(LoraOperationStage::checking_updates, 0, u"正在檢查更新…");
    std::string local;
    const bool available = installed_model_is_complete(&local);
    std::string fingerprint;
    if (available) {
        fingerprint = compute_base_model_fingerprint(
            assets_root_ / model_repository_directory / widen(local));
        training_data_->migrate_legacy_base_model_fingerprint(fingerprint);
        training_data_->register_lora_base_model(LoraBaseModel{
            .fingerprint = fingerprint, .revision = local,
            .output_model_path = assets_root_ / L"runs" /
                widen("base-" + fingerprint) / L"base-Q4_K_M.gguf",
            .model_repository = std::string(model_repository)}, true);
        training_data_->set_active_base_model_fingerprint(fingerprint);
    }
    {
        std::lock_guard lock(status_mutex_);
        status_.model_available = available;
        status_.model_update_available = false;
        status_.model_revision = available ? utf8::utf8to16(local) : std::u16string{};
        status_.base_model_fingerprint = fingerprint;
        status_.base_model_output_path = available ? (assets_root_ / L"runs" /
            widen("base-" + fingerprint) / L"base-Q4_K_M.gguf").u16string() :
            std::u16string{};
    }
    refresh_cuda_runtime();

    std::vector<std::wstring> urls{std::wstring(model_revision_url)};
    std::u16string trainer_error;
    try {
        urls.push_back(trainer_release_url());
    } catch (const std::exception& error) {
        trainer_error = to_utf16(error.what());
    }
    auto responses = http_transfer_.get_texts(std::move(urls), metadata_size_limit);
    const auto body = [](const HttpTextResult& response) -> const std::string& {
        if (!response) std::rethrow_exception(response.error());
        return *response;
    };

    std::u16string model_error;
    std::string remote;
    try {
        remote = parse_model_revision(body(responses[0]));
    } catch (const std::exception& error) {
        model_error = to_utf16(error.what());
    }
    std::optional<TrainerReleaseManifest> manifest;
    if (trainer_error.empty()) {
        try {
            manifest = parse_trainer_release(body(responses[1]));
            const auto asset = manifest->assets.find(std::string(trainer_asset));
            if (asset == manifest->assets.end() || !valid_trainer_asset(asset->second))
                throw std::runtime_error("This release has no Windows LoRA trainer download");
        } catch (const std::exception& error) {
            manifest.reset();
            trainer_error = to_utf16(error.what());
        }
    }

    std::lock_guard lock(status_mutex_);
    if (model_error.empty()) {
        status_.model_update_available = !available || local != remote;
        status_.model_revision = utf8::utf8to16(available ? local : remote);
    }
    if (manifest) {
        status_.trainer_release_version = to_utf16(manifest->version);
        status_.trainer_update_available =
            status_.trainer_version != status_.trainer_release_version ||
            status_.trainer_commit != to_utf16(manifest->commit);
    } else {
        status_.trainer_release_version.clear();
        status_.trainer_update_available = false;
    }
    status_.trainer_message = std::move(trainer_error);
    status_.stage = !status_.output_model_path.empty()
        ? LoraOperationStage::completed
        : (available ? LoraOperationStage::model_ready : LoraOperationStage::idle);
    status_.progress = 0;
    status_.message = std::move(model_error);
}

void LoraTrainingManager::download_asset(
    const std::string& revision, std::string_view filename,
    double progress_start, double progress_end) {
    const auto directory = assets_root_ / model_repository_directory / widen(revision);
    std::filesystem::create_directories(directory);
    const auto destination = directory / widen(filename);
    const auto partial = destination.wstring() + L".partial";
    std::error_code error;
    std::filesystem::remove(partial, error);

    std::ofstream output(partial, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("unable to create model download file");
    try {
        http_transfer_.get_stream(
            L"https://huggingface.co" + request_path(revision, filename),
            [&](const std::uint8_t* bytes, std::uint32_t count,
                std::uint64_t received, std::uint64_t total) {
            output.write(reinterpret_cast<const char*>(bytes), count);
            if (!output) throw std::runtime_error("unable to write model download");
            const double fraction = total == 0 ? 0 :
                std::min(1.0, static_cast<double>(received) / static_cast<double>(total));
            set_status(LoraOperationStage::downloading_model,
                       progress_start + (progress_end - progress_start) * fraction,
                       u"正在下載 " + utf8::utf8to16(std::string(filename)));
            });
        output.flush();
        if (!output) {
            throw std::runtime_error("model download is incomplete");
        }
        output.close();
        std::filesystem::remove(destination, error);
        error.clear();
        std::filesystem::rename(partial, destination, error);
        if (error) throw std::filesystem::filesystem_error(
            "unable to publish model asset", partial, destination, error);
    } catch (...) {
        output.close();
        std::filesystem::remove(partial, error);
        throw;
    }
}

void LoraTrainingManager::download_model_worker() {
    set_status(LoraOperationStage::checking_model, 0, u"正在取得基礎模型版本…");
    const std::string revision = resolve_remote_revision();
    std::string local;
    std::string local_fingerprint;
    if (installed_model_is_complete(&local)) {
        local_fingerprint = compute_base_model_fingerprint(
            assets_root_ / model_repository_directory / widen(local));
        training_data_->migrate_legacy_base_model_fingerprint(
            local_fingerprint);
        training_data_->register_lora_base_model(LoraBaseModel{
            .fingerprint = local_fingerprint, .revision = local,
            .output_model_path = assets_root_ / L"runs" /
                widen("base-" + local_fingerprint) / L"base-Q4_K_M.gguf",
            .model_repository = std::string(model_repository)}, true);
    } else if (std::ranges::any_of(training_data_->lora_training_history(),
            [](const LoraTrainingRun& run) {
                return run.base_model_fingerprint.empty();
            })) {
        throw std::runtime_error(
            "舊版基礎模型檔案遺失，無法安全識別既有訓練紀錄；已取消模型更新。");
    }
    if (installed_model_is_complete(&local) && local == revision) {
        training_data_->set_active_base_model_fingerprint(local_fingerprint);
        std::lock_guard lock(status_mutex_);
        status_.stage = LoraOperationStage::model_ready;
        status_.progress = 1;
        status_.message = u"基礎模型已是最新版本";
        status_.model_available = true;
        status_.model_update_available = false;
        status_.model_revision = utf8::utf8to16(revision);
        status_.base_model_fingerprint = local_fingerprint;
        status_.base_model_output_path = (assets_root_ / L"runs" /
            widen("base-" + local_fingerprint) / L"base-Q4_K_M.gguf").u16string();
        return;
    }

    download_asset(revision, model_files[0], 0.00, 0.02);
    download_asset(revision, model_files[1], 0.02, 0.05);
    download_asset(revision, model_files[2], 0.05, 1.00);
    throw_if_cancelled(cancelling_);

    const auto root = assets_root_ / model_repository_directory;
    const auto fingerprint = compute_base_model_fingerprint(root / widen(revision));
    const auto partial = root / L"current.revision.partial";
    const auto current = root / L"current.revision";
    {
        std::ofstream output(partial, std::ios::binary | std::ios::trunc);
        output << revision << '\n';
        output.flush();
        if (!output) throw std::runtime_error("unable to store model revision");
    }
    std::error_code error;
    std::filesystem::remove(current, error);
    error.clear();
    std::filesystem::rename(partial, current, error);
    if (error) throw std::filesystem::filesystem_error(
        "unable to publish model revision", partial, current, error);

    training_data_->migrate_legacy_base_model_fingerprint(fingerprint);
    training_data_->register_lora_base_model(LoraBaseModel{
        .fingerprint = fingerprint, .revision = revision,
        .output_model_path = assets_root_ / L"runs" /
            widen("base-" + fingerprint) / L"base-Q4_K_M.gguf",
        .model_repository = std::string(model_repository)}, true);
    training_data_->set_active_base_model_fingerprint(fingerprint);

    std::lock_guard lock(status_mutex_);
    status_.stage = LoraOperationStage::model_ready;
    status_.progress = 1;
    status_.message = u"基礎模型下載完成";
    status_.model_available = true;
    status_.model_update_available = false;
    status_.model_revision = utf8::utf8to16(revision);
    status_.base_model_fingerprint = fingerprint;
    status_.base_model_output_path = (assets_root_ / L"runs" /
        widen("base-" + fingerprint) / L"base-Q4_K_M.gguf").u16string();
}

void LoraTrainingManager::install_trainer_worker() {
    set_status(LoraOperationStage::checking_trainer, 0,
               u"正在查詢 LoRA 訓練器版本…");
    const auto manifest = resolve_trainer_release(http_transfer_);
    const std::string asset_name(trainer_asset);
    const auto asset = manifest.assets.find(asset_name);
    if (asset == manifest.assets.end())
        throw std::runtime_error("This release has no Windows LoRA trainer download");
    if (!valid_trainer_asset(asset->second))
        throw std::runtime_error("LoRA trainer asset metadata is invalid");

    const auto root = local_app_data_root() / L"tools" / L"lora";
    const auto relative = manifest.version + "/" + asset_name;
    const auto destination = root / widen(relative);
    const auto matches_release = [&](const std::filesystem::path& directory) {
        const auto body = read_text(directory / L"llavon-lora-manifest.json");
        const auto parsed = rfl::json::read<InstalledTrainerManifest>(body);
        std::error_code ignored;
        return parsed && parsed.value().version == manifest.version &&
               parsed.value().trainerApi == manifest.trainerApi &&
               parsed.value().commit == manifest.commit &&
               parsed.value().backend == "cpu" &&
               std::filesystem::is_regular_file(
                   directory / L"llavon-lora.exe", ignored);
    };
    const auto finish_install = [&](bool cleanup_complete = true) {
        if (!prune_obsolete_lora_trainers(root, manifest.version))
            cleanup_complete = false;
        refresh_installed_trainer();
        refresh_cuda_runtime();
        {
            std::lock_guard lock(status_mutex_);
            status_.trainer_release_version = to_utf16(manifest.version);
            status_.trainer_update_available = false;
        }
        finish_trainer_operation(u"LoRA 訓練器已安裝", cleanup_complete
            ? u""
            : u"部分舊版檔案無法清除；請關閉使用中的訓練器後重新安裝");
    };
    if (matches_release(destination)) {
        select_trainer(root, relative);
        finish_install();
        return;
    }

    const auto downloads = local_app_data_root() / L"downloads";
    std::filesystem::create_directories(downloads);
    const auto archive = downloads /
        (L"llavon-lora-" + widen(run_name()) + L".zip");
    const auto staging = root /
        (L".staging-" + widen(run_name()) + L"-" +
         std::to_wstring(GetCurrentProcessId()));
    const auto backup = root /
        (L".backup-" + widen(run_name()) + L"-" +
         std::to_wstring(GetCurrentProcessId()));
    struct Cleanup {
        std::filesystem::path archive;
        std::filesystem::path staging;
        ~Cleanup() {
            std::error_code ignored;
            std::filesystem::remove(archive, ignored);
            std::filesystem::remove_all(staging, ignored);
        }
    } cleanup{archive, staging};
    std::ofstream output(archive, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("unable to save LoRA archive");
    std::uint64_t received = 0;
    http_transfer_.get_stream(widen(asset->second.url),
        [&](const std::uint8_t* bytes, std::uint32_t count,
            std::uint64_t current, std::uint64_t) {
            if (current > asset->second.size)
                throw std::runtime_error("LoRA archive exceeds the manifest size");
            output.write(reinterpret_cast<const char*>(bytes), count);
            if (!output) throw std::runtime_error("unable to write LoRA archive");
            received = current;
            set_status(LoraOperationStage::installing_trainer,
                0.8 * static_cast<double>(current) /
                    static_cast<double>(asset->second.size),
                u"正在下載 LoRA 訓練器…");
        });
    output.close();
    throw_if_cancelled(cancelling_);
    if (received != asset->second.size ||
        sha256_file(archive) != asset->second.sha256)
        throw std::runtime_error("LoRA archive SHA-256 or size mismatch");

    set_status(LoraOperationStage::installing_trainer, 0.85,
               u"正在解壓縮 LoRA 訓練器…");
    std::string listing;
    run_process(system_tar(), {L"-tf", archive.wstring()}, false, &listing);
    validate_archive_listing(listing);
    std::filesystem::create_directories(staging);
    run_process(system_tar(),
                {L"-xf", archive.wstring(), L"-C", staging.wstring()}, false);
    throw_if_cancelled(cancelling_);
    for (const auto& entry : std::filesystem::recursive_directory_iterator(staging)) {
        const auto attributes = GetFileAttributesW(entry.path().c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES ||
            (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            throw std::runtime_error("LoRA archive contains a reparse point");
    }
    if (!matches_release(staging))
        throw std::runtime_error("extracted LoRA trainer did not match the release");
    std::filesystem::create_directories(destination.parent_path());
    const bool had_previous = std::filesystem::exists(destination);
    if (had_previous) std::filesystem::rename(destination, backup);
    try {
        std::filesystem::rename(staging, destination);
        select_trainer(root, relative);
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove_all(destination, ignored);
        if (had_previous) {
            std::filesystem::rename(backup, destination, ignored);
        }
        throw;
    }
    std::error_code cleanup_error;
    if (had_previous) std::filesystem::remove_all(backup, cleanup_error);
    finish_install(!cleanup_error);
}
void LoraTrainingManager::finish_trainer_operation(std::u16string message,
                                                   std::u16string trainer_warning) {
    std::lock_guard lock(status_mutex_);
    status_.trainer_message = std::move(trainer_warning);
    status_.stage = !status_.output_model_path.empty()
        ? LoraOperationStage::completed
        : (status_.model_available ? LoraOperationStage::model_ready
                                   : LoraOperationStage::idle);
    status_.progress = 0;
    status_.message = std::move(message);
}

void LoraTrainingManager::refresh_cuda_runtime() {
    struct RuntimeEntry {
        std::string backend;
        bool installed;
    };
    struct RuntimeList {
        std::vector<RuntimeEntry> runtimes;
    };
    auto state = CudaRuntimeState::unknown;
    const auto trainer = trainer_executable();
    std::error_code error;
    if (std::filesystem::is_regular_file(trainer, error)) {
        try {
            std::string output;
            run_process(trainer, {
                L"runtime", L"list", L"--json",
                L"--runtime-root", cuda_runtime_root().wstring(),
            }, false, &output);
            const auto parsed = rfl::json::read<RuntimeList>(output);
            if (!parsed) throw std::runtime_error("invalid runtime list");
            state = CudaRuntimeState::unsupported;
            for (const auto& runtime : parsed.value().runtimes) {
                if (runtime.backend == "cuda")
                    state = runtime.installed ? CudaRuntimeState::installed
                                              : CudaRuntimeState::not_installed;
            }
        } catch (const std::exception&) {
            if (cancelling_.load(std::memory_order_acquire)) throw;
            // Trainers released before `llavon-lora runtime` reject the command.
            state = CudaRuntimeState::unsupported;
        }
    }
    std::lock_guard lock(status_mutex_);
    status_.cuda_runtime = state;
}

void LoraTrainingManager::install_cuda_runtime_worker() {
    struct RuntimeEvent {
        std::string event;
        std::optional<std::string> phase;
        std::optional<std::uint64_t> received;
        std::optional<std::uint64_t> total;
    };
    set_status(LoraOperationStage::installing_trainer, 0,
               u"正在向 NuGet 查詢 CUDA 執行階段…");
    const auto trainer = trainer_executable();
    std::error_code error;
    if (!std::filesystem::is_regular_file(trainer, error))
        throw std::runtime_error("請先下載 LoRA 訓練器");
    refresh_cuda_runtime();
    {
        std::lock_guard lock(status_mutex_);
        if (status_.cuda_runtime == CudaRuntimeState::unsupported)
            throw std::runtime_error("目前安裝的訓練器不支援 CUDA 執行階段，請先更新訓練器");
    }
    const auto gigabytes = [](std::uint64_t bytes) {
        return std::format("{:.2f}", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    };
    run_process(trainer, {
        L"runtime", L"install", L"--backend", L"cuda", L"--json",
        L"--runtime-root", cuda_runtime_root().wstring(),
    }, false, nullptr, [&](std::string_view line) {
        const auto parsed = rfl::json::read<RuntimeEvent>(line);
        if (!parsed || parsed.value().event != "progress") return;
        const auto& event = parsed.value();
        const auto phase = event.phase.value_or("");
        const auto received = event.received.value_or(0);
        const auto total = event.total.value_or(0);
        if (phase == "resolve") return;
        if (phase == "restitch") {
            set_status(LoraOperationStage::installing_trainer, 0.97,
                       u"正在組合 CUDA 執行階段的大型檔案…");
            return;
        }
        if (total == 0) return;
        set_status(LoraOperationStage::installing_trainer,
            0.95 * static_cast<double>(received) / static_cast<double>(total),
            to_utf16("正在下載 CUDA 執行階段… " + gigabytes(received) + " / " +
                     gigabytes(total) + " GB"));
    });
    refresh_cuda_runtime();
    finish_trainer_operation(u"CUDA 加速元件已安裝");
}

void LoraTrainingManager::remove_cuda_runtime_worker() {
    set_status(LoraOperationStage::installing_trainer, 0,
               u"正在移除 CUDA 執行階段…");
    const auto trainer = trainer_executable();
    std::error_code error;
    if (!std::filesystem::is_regular_file(trainer, error))
        throw std::runtime_error("LoRA trainer is not installed");
    run_process(trainer, {
        L"runtime", L"remove", L"--backend", L"cuda", L"--json",
        L"--runtime-root", cuda_runtime_root().wstring(),
    }, false);
    refresh_cuda_runtime();
    finish_trainer_operation(u"CUDA 加速元件已移除");
}

int LoraTrainingManager::run_process(
    const std::filesystem::path& executable,
    const std::vector<std::wstring>& arguments,
    bool parse_training_progress,
    std::string* captured_output,
    const std::function<void(std::string_view)>& on_line) {
    std::string last_line;
    double progress = 0.05;
    const auto exit_code = run_lora_process(executable, arguments, cancelling_,
        [&](std::string_view line) {
            last_line = line;
            if (on_line) on_line(line);
            if (captured_output) {
                if (captured_output->size() + line.size() + 1 > 4 * 1024 * 1024)
                    throw std::runtime_error("LoRA process output is too large");
                captured_output->append(line);
                captured_output->push_back('\n');
            }
            if (!parse_training_progress) return;
            if (line.starts_with("step=")) {
                const auto slash = line.find('/');
                const auto space = line.find(' ', 5);
                if (slash != std::string_view::npos && space != std::string_view::npos &&
                    slash > 5 && space > slash + 1) {
                    std::uint64_t step = 0;
                    std::uint64_t total = 0;
                    const auto step_result = std::from_chars(line.data() + 5, line.data() + slash, step);
                    const auto total_result = std::from_chars(line.data() + slash + 1, line.data() + space, total);
                    if (step_result.ec == std::errc{} && step_result.ptr == line.data() + slash &&
                        total_result.ec == std::errc{} && total_result.ptr == line.data() + space && total > 0) {
                        progress = std::max(progress, 0.05 + 0.80 * std::min(1.0,
                            static_cast<double>(step) / static_cast<double>(total)));
                    }
                }
            }
            // Loading, device initialization and validation can take longer
            // than an optimizer step. Publish them too, without resetting the
            // progress bar at every validation pass.
            set_status(LoraOperationStage::training, progress, to_utf16(line));
        });
    if (exit_code != 0) {
        throw std::runtime_error(last_line.empty()
            ? "LoRA process failed (exit code " + std::to_string(exit_code) + ")"
            : "LoRA process: " + last_line);
    }
    return 0;
}

void LoraTrainingManager::training_worker() {
    throw_if_cancelled(cancelling_);
    if (pending_event_ids_.empty()) {
        throw std::invalid_argument("at least one training record must be selected");
    }
    if (pending_options_.train_until_remembered) {
        std::map<std::pair<std::u16string, std::string>, std::u16string> answers;
        for (const auto& record : pending_records_) {
            const auto [found, inserted] = answers.try_emplace(
                std::pair{record.context, record.padding_json}, record.answer);
            if (!inserted && found->second != record.answer) {
                throw std::invalid_argument(
                    "警告：訓練資料有相同輸入但不同答案，請刪除衝突資料後再使用「訓練直到記住」。");
            }
        }
    }
    std::string revision;
    if (!pending_options_.base_model_revision.empty()) {
        revision = pending_options_.base_model_revision;
    } else if (!installed_model_is_complete(&revision)) {
        throw std::runtime_error("base training model has not been downloaded");
    }
    auto fingerprint = compute_base_model_fingerprint(
        assets_root_ / model_repository_directory / widen(revision));
    if (!pending_options_.base_model_fingerprint.empty() &&
        fingerprint != pending_options_.base_model_fingerprint)
        throw std::runtime_error("selected base model fingerprint does not match its files");
    training_data_->migrate_legacy_base_model_fingerprint(fingerprint);
    const auto& previous_run = pending_base_run_;
    if (previous_run) {
        if (previous_run->rank != pending_options_.rank ||
            previous_run->alpha != pending_options_.alpha ||
            previous_run->dropout != pending_options_.dropout ||
            previous_run->target_modules != pending_options_.target_modules) {
            throw std::runtime_error(
                "目前參數與上一版模型不相容，無法接續訓練。");
        }
        revision = previous_run->base_model_revision;
        fingerprint = previous_run->base_model_fingerprint;
        if (!std::filesystem::is_regular_file(
                previous_run->adapter_path / L"adapter_model.safetensors")) {
            throw std::runtime_error("previous LoRA adapter is missing");
        }
    }
    const auto trainer = compatible_trainer();
    std::error_code error;
    CudaRuntimeState cuda_runtime;
    {
        std::lock_guard lock(status_mutex_);
        cuda_runtime = status_.cuda_runtime;
    }
    if (pending_options_.device == 2 && cuda_runtime == CudaRuntimeState::not_installed) {
        throw std::runtime_error("使用 CUDA 訓練前，請先在「安裝」區塊下載 CUDA 執行階段");
    }

    set_status(LoraOperationStage::preparing_data, 0.01,
               u"正在由 service 轉換訓練資料…");
    const auto& records = pending_records_;
    const auto model_directory = assets_root_ / model_repository_directory / widen(revision);
    const auto run_directory = assets_root_ / L"runs" / widen(run_name());
    const auto dataset_path = run_directory / L"training.jsonl";
    struct DatasetCleanup {
        std::filesystem::path path;
        ~DatasetCleanup() {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
            path += L".partial";
            std::filesystem::remove(path, ignored);
        }
    } cleanup{dataset_path};
    const auto adapter_directory = run_directory / L"adapter";
    const auto training_adapter_directory = pending_options_.stabilize_intruders
        ? run_directory / L"adapter-before-stabilization"
        : adapter_directory;
    const auto f16_path = run_directory / L"personalized-f16.gguf";
    const auto gguf_path = run_directory / L"personalized-Q4_K_M.gguf";
    const auto config_path = model_directory / L"config.json";
    const auto vocabulary_path = run_directory / gguf_vocabulary_file;
    const auto dataset = write_lora_numeric_dataset(
        records, tables_directory_, config_path, dataset_path,
        pending_options_.max_sequence_length);
    const auto batches_per_epoch =
        (dataset.samples + static_cast<std::size_t>(pending_options_.batch_size) - 1) /
        static_cast<std::size_t>(pending_options_.batch_size);
    const auto updates_per_epoch =
        (batches_per_epoch +
         static_cast<std::size_t>(pending_options_.gradient_accumulation) - 1) /
        static_cast<std::size_t>(pending_options_.gradient_accumulation);
    if (pending_options_.max_steps > 0 &&
        static_cast<std::size_t>(pending_options_.max_steps) < updates_per_epoch) {
        throw std::invalid_argument(
            "max steps must cover at least one full epoch so every selected record is trained");
    }
    const auto total_updates = static_cast<std::uint64_t>(updates_per_epoch) *
        static_cast<std::uint64_t>(pending_options_.epochs);
    if (static_cast<std::uint64_t>(pending_options_.warmup_steps) >
        (pending_options_.max_steps > 0
             ? std::min(total_updates,
                        static_cast<std::uint64_t>(pending_options_.max_steps))
             : total_updates)) {
        throw std::invalid_argument("warmup steps exceed the training update count");
    }
    const auto training_request = run_directory / L"training_request.json";
    std::string training_request_json;
    {
        struct TrainingRequest {
            std::int32_t preset_version;
            bool only_manually_selected;
            bool train_until_remembered;
            bool only_train_incorrect;
            bool use_candidate_loss;
            bool stabilize_intruders;
            std::int64_t parent_id;
            std::string base_model_fingerprint;
            std::string base_model_revision;
            std::string trainer_commit;
            std::string trainer_version;
            std::string trainer_backend;
            std::size_t record_count;
            std::size_t skipped_record_count;
            std::size_t sample_count;
            std::size_t supervised_positions;
            std::int64_t pad_token_id;
            std::int32_t rank;
            double alpha;
            double dropout;
            std::int32_t batch_size;
            std::int32_t gradient_accumulation;
            std::int32_t epochs;
            std::int32_t max_steps;
            double learning_rate;
            double weight_decay;
            std::int32_t warmup_steps;
            double max_gradient_norm;
            std::int32_t save_every;
            std::int32_t device;
            std::int32_t seed;
            bool shuffle;
            std::int32_t max_sequence_length;
            std::string dtype;
            std::string target_modules;
        };
        std::string installed_trainer_version;
        std::string installed_trainer_backend;
        {
            std::lock_guard lock(status_mutex_);
            installed_trainer_version = utf8::utf16to8(status_.trainer_version);
            installed_trainer_backend = utf8::utf16to8(status_.trainer_backend);
        }
        const TrainingRequest request{
            .preset_version = 1,
            .only_manually_selected = pending_options_.only_manually_selected,
            .train_until_remembered = pending_options_.train_until_remembered,
            .only_train_incorrect = pending_options_.only_train_incorrect,
            .use_candidate_loss = pending_options_.use_candidate_loss,
            .stabilize_intruders = pending_options_.stabilize_intruders,
            .parent_id = previous_run ? previous_run->id : 0,
            .base_model_fingerprint = fingerprint,
            .base_model_revision = revision,
            .trainer_commit = trainer_commit,
            .trainer_version = std::move(installed_trainer_version),
            .trainer_backend = std::move(installed_trainer_backend),
            .record_count = dataset.written,
            .skipped_record_count = dataset.skipped,
            .sample_count = dataset.samples,
            .supervised_positions = dataset.supervised_positions,
            .pad_token_id = dataset.pad_token_id,
            .rank = pending_options_.rank,
            .alpha = pending_options_.alpha,
            .dropout = pending_options_.dropout,
            .batch_size = pending_options_.batch_size,
            .gradient_accumulation = pending_options_.gradient_accumulation,
            .epochs = pending_options_.epochs,
            .max_steps = pending_options_.max_steps,
            .learning_rate = pending_options_.learning_rate,
            .weight_decay = pending_options_.weight_decay,
            .warmup_steps = pending_options_.warmup_steps,
            .max_gradient_norm = pending_options_.max_gradient_norm,
            .save_every = pending_options_.save_every,
            .device = pending_options_.device,
            .seed = pending_options_.seed,
            .shuffle = pending_options_.shuffle,
            .max_sequence_length = pending_options_.max_sequence_length,
            .dtype = utf8::utf16to8(pending_options_.dtype),
            .target_modules = utf8::utf16to8(pending_options_.target_modules),
        };
        training_request_json = rfl::json::write(request);
        std::ofstream output(training_request, std::ios::binary | std::ios::trunc);
        if (!output) throw std::runtime_error("unable to save LoRA training parameters");
        output << training_request_json << '\n';
        output.flush();
        if (!output) throw std::runtime_error("unable to save LoRA training parameters");
    }

    throw_if_cancelled(cancelling_);
    set_status(LoraOperationStage::training, 0.05,
               u"已準備 " + std::u16string(utf8::utf8to16(
                   std::to_string(dataset.written))) + u" 筆紀錄、" +
               std::u16string(utf8::utf8to16(std::to_string(dataset.samples))) +
               u" 個樣本，正在啟動訓練…");
    std::vector<std::wstring> train_arguments{
        L"train",
        L"--model-config", config_path.wstring(),
        L"--model", model_directory.wstring(),
        L"--train-data", dataset_path.wstring(),
        L"--output-dir", training_adapter_directory.wstring(),
        L"--target-modules", std::wstring(pending_options_.target_modules.begin(),
                                           pending_options_.target_modules.end()),
        L"--pad-token-id", std::to_wstring(dataset.pad_token_id),
        L"--max-seq-length", std::to_wstring(pending_options_.max_sequence_length),
        L"--rank", std::to_wstring(pending_options_.rank),
        L"--alpha", real_argument(pending_options_.alpha),
        L"--dropout", real_argument(pending_options_.dropout),
        L"--batch-size", std::to_wstring(pending_options_.batch_size),
        L"--gradient-accumulation", std::to_wstring(pending_options_.gradient_accumulation),
        L"--epochs", std::to_wstring(pending_options_.epochs),
        L"--max-steps", std::to_wstring(pending_options_.max_steps),
        L"--learning-rate", real_argument(pending_options_.learning_rate),
        L"--weight-decay", real_argument(pending_options_.weight_decay),
        L"--warmup-steps", std::to_wstring(pending_options_.warmup_steps),
        L"--max-grad-norm", real_argument(pending_options_.max_gradient_norm),
        L"--save-every", std::to_wstring(pending_options_.save_every),
        L"--device", pending_options_.device == 2 ? L"cuda" :
                       (pending_options_.device == 1 ? L"cpu" : L"auto"),
        L"--dtype", std::wstring(pending_options_.dtype.begin(),
                                  pending_options_.dtype.end()),
        L"--seed", std::to_wstring(pending_options_.seed),
    };
    if (previous_run) {
        train_arguments.push_back(L"--resume-adapter");
        train_arguments.push_back(previous_run->adapter_path.wstring());
    }
    if (pending_options_.train_until_remembered) {
        train_arguments.push_back(L"--train-until-remembered");
    }
    if (pending_options_.only_train_incorrect) {
        train_arguments.push_back(L"--only-train-incorrect");
    }
    if (!pending_options_.use_candidate_loss) {
        train_arguments.push_back(L"--no-candidate-loss");
    }
    if (!pending_options_.shuffle) train_arguments.push_back(L"--no-shuffle");
    // auto uses the CUDA runtime when it is installed; trainers released
    // before `llavon-lora runtime` reject the option.
    if (cuda_runtime == CudaRuntimeState::installed ||
        cuda_runtime == CudaRuntimeState::not_installed) {
        train_arguments.push_back(L"--runtime-root");
        train_arguments.push_back(cuda_runtime_root().wstring());
    }
    run_process(trainer, train_arguments, true);
    std::filesystem::remove(dataset_path);

    throw_if_cancelled(cancelling_);
    if (pending_options_.stabilize_intruders) {
        set_status(LoraOperationStage::exporting_model, 0.86,
                   u"訓練完成，正在降低模型遺忘…");
        run_process(trainer, {
            L"stabilize-adapter",
            L"--model", model_directory.wstring(),
            L"--adapter", training_adapter_directory.wstring(),
            L"--output-dir", adapter_directory.wstring(),
            L"--scale", L"0.9",
            L"--force",
        }, false);
    }

    throw_if_cancelled(cancelling_);
    set_status(LoraOperationStage::exporting_model, 0.90,
               u"訓練完成，正在匯出並量化 GGUF…");
    run_process(trainer, export_gguf_arguments(model_directory, vocabulary_path,
        adapter_directory, f16_path, gguf_path), false);
    std::filesystem::remove(f16_path, error);
    std::filesystem::remove(vocabulary_path, error);
    if (!std::filesystem::is_regular_file(gguf_path, error)) {
        throw std::runtime_error("trainer completed without producing a GGUF model");
    }
    const auto final_adapter = rfl::json::read<PeftAdapterConfig>(
        read_text(adapter_directory / L"adapter_config.json")).value();
    const LoraTrainingRun completed_run{
        .parent_id = previous_run ? previous_run->id : 0,
        .base_model_fingerprint = fingerprint,
        .base_model_revision = revision,
        .adapter_path = adapter_directory,
        .output_model_path = gguf_path,
        .completed_at_utc = utc_now(),
        .record_count = dataset.written,
        .cumulative_record_count = dataset.written +
            (previous_run ? previous_run->cumulative_record_count : 0),
        .optimizer_steps = training_steps(adapter_directory),
        .rank = final_adapter.r,
        .alpha = final_adapter.lora_alpha,
        .dropout = pending_options_.dropout,
        .target_modules = pending_options_.target_modules,
        .training_request_json = std::move(training_request_json),
    };
    if (!training_data_->complete_lora_training(
            completed_run, dataset.included_event_ids)) {
        throw std::runtime_error("model completed but training records could not be marked trained");
    }
    if (pending_options_.stabilize_intruders) {
        std::filesystem::remove_all(training_adapter_directory, error);
    }
    std::lock_guard lock(status_mutex_);
    status_.stage = LoraOperationStage::completed;
    status_.progress = 1;
    status_.message.clear();
    status_.output_model_path = gguf_path.u16string();
}

}  // namespace llavon::service
