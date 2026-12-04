#include "service/model_revision_cleanup.hpp"
#include "service/process_mta.hpp"
#include "service/winrt_http.hpp"
#include "model_asset.hpp"

#include <windows.h>
#include <bcrypt.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace model_asset = llavon::service::model_asset;

bool is_hex(std::wstring_view value, std::size_t length) {
    return value.size() == length && std::ranges::all_of(value, [](wchar_t c) {
        return (c >= L'0' && c <= L'9') ||
               (c >= L'a' && c <= L'f') ||
               (c >= L'A' && c <= L'F');
    });
}

std::filesystem::path model_root() {
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_CREATE,
                                    nullptr, &raw)))
        throw std::runtime_error("unable to locate ProgramData");
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(raw, CoTaskMemFree);
    return std::filesystem::path(owned.get()) / L"Llavon IME" / L"models";
}

std::string sha256_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("unable to open model for verification");
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        throw std::runtime_error("unable to initialize SHA-256");
    struct AlgorithmCloser {
        BCRYPT_ALG_HANDLE handle;
        ~AlgorithmCloser() { BCryptCloseAlgorithmProvider(handle, 0); }
    } close_algorithm{algorithm};
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) < 0)
        throw std::runtime_error("unable to create SHA-256 hash");
    struct HashCloser {
        BCRYPT_HASH_HANDLE handle;
        ~HashCloser() { BCryptDestroyHash(handle); }
    } close_hash{hash};
    std::vector<char> buffer(1024 * 1024);
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count > 0 && BCryptHashData(hash,
                reinterpret_cast<PUCHAR>(buffer.data()),
                static_cast<ULONG>(count), 0) < 0)
            throw std::runtime_error("unable to hash model");
    }
    if (!input.eof()) throw std::runtime_error("unable to read model completely");
    std::array<std::uint8_t, 32> digest{};
    if (BCryptFinishHash(hash, digest.data(),
                         static_cast<ULONG>(digest.size()), 0) < 0)
        throw std::runtime_error("unable to finish SHA-256");
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(64);
    for (const auto byte : digest) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 15]);
    }
    return result;
}

void publish_revision(const std::filesystem::path& root,
                      std::wstring_view revision) {
    const auto partial = root / L"current.revision.partial";
    const auto current = root / L"current.revision";
    {
        std::ofstream output(partial, std::ios::binary | std::ios::trunc);
        for (const wchar_t c : revision) output.put(static_cast<char>(c));
        output.put('\n');
        output.flush();
        if (!output) throw std::runtime_error("unable to write model revision");
    }
    if (!MoveFileExW(partial.c_str(), current.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code ignored;
        std::filesystem::remove(partial, ignored);
        throw std::runtime_error("unable to publish model revision");
    }
}

bool move_verified_model(const std::filesystem::path& root, std::wstring_view revision,
                         const std::filesystem::path& destination, std::string_view expected,
                         std::uint64_t expected_size) {
    std::error_code error;
    for (std::filesystem::directory_iterator entry(root, error), end;
         !error && entry != end; entry.increment(error)) {
        const std::wstring name = entry->path().filename().native();
        std::error_code status_error;
        if (!is_hex(name, 40) ||
            CompareStringOrdinal(name.data(), static_cast<int>(name.size()), revision.data(),
                                 static_cast<int>(revision.size()), TRUE) == CSTR_EQUAL ||
            entry->symlink_status(status_error).type() != std::filesystem::file_type::directory)
            continue;
        const auto candidate = entry->path() / model_asset::filename;
        std::error_code candidate_error;
        if (std::filesystem::symlink_status(candidate, candidate_error).type() !=
                std::filesystem::file_type::regular ||
            std::filesystem::file_size(candidate, candidate_error) != expected_size ||
            candidate_error)
            continue;
        try {
            if (sha256_file(candidate) != expected) continue;
        } catch (const std::runtime_error&) {
            continue;
        }
        if (MoveFileExW(candidate.c_str(), destination.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return true;
    }
    return false;
}

void install_model(std::wstring_view revision, std::wstring_view expected_sha,
                   std::uint64_t expected_size) {
    if (!is_hex(revision, 40) || !is_hex(expected_sha, 64) || expected_size == 0)
        throw std::invalid_argument("invalid model metadata");
    const auto root = model_root();
    const auto destination = root / std::wstring(revision) / model_asset::filename;
    std::string expected;
    expected.reserve(expected_sha.size());
    for (const wchar_t c : expected_sha)
        expected.push_back(static_cast<char>(c));
    std::ranges::transform(expected, expected.begin(), [](char c) {
        return c >= 'A' && c <= 'F' ? static_cast<char>(c - 'A' + 'a') : c;
    });
    std::error_code error;
    if (std::filesystem::is_regular_file(destination, error) &&
        std::filesystem::file_size(destination, error) == expected_size && !error &&
        sha256_file(destination) == expected) {
        publish_revision(root, revision);
        llavon::service::remove_stale_model_revisions(root, revision);
        std::wcout << L"Model already verified; download skipped.\n";
        return;
    }
    std::filesystem::create_directories(destination.parent_path());
    const auto partial = destination.wstring() + L".partial." +
                         std::to_wstring(GetCurrentProcessId());
    struct PartialCleanup {
        std::filesystem::path path;
        ~PartialCleanup() { std::error_code ignored; std::filesystem::remove(path, ignored); }
    } cleanup{partial};
    if (move_verified_model(root, revision, destination, expected, expected_size)) {
        publish_revision(root, revision);
        llavon::service::remove_stale_model_revisions(root, revision);
        std::wcout << L"Model reused from a previous revision; download skipped.\n";
        return;
    }
    std::ofstream output(partial, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("unable to create model download");
    const std::wstring url =
        std::wstring(model_asset::download_root) + std::wstring(revision) + L"/" +
        model_asset::filename + L"?download=true";
    llavon::service::WinrtHttpTransfer transfer;
    std::uint64_t received = 0;
    transfer.get_stream(url, [&](const std::uint8_t* bytes, std::uint32_t count,
                                 std::uint64_t current, std::uint64_t) {
        if (current > expected_size) throw std::runtime_error("model exceeds expected size");
        output.write(reinterpret_cast<const char*>(bytes), count);
        if (!output) throw std::runtime_error("unable to write model download");
        received = current;
    });
    output.close();
    if (received != expected_size || sha256_file(partial) != expected)
        throw std::runtime_error("model size or SHA-256 mismatch");
    if (!MoveFileExW(partial.c_str(), destination.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        throw std::runtime_error("unable to publish verified model");
    publish_revision(root, revision);
    llavon::service::remove_stale_model_revisions(root, revision);
    std::wcout << L"Model download complete.\n";
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        const llavon::service::ProcessMta process_mta;
        if (argc != 5 || std::wstring_view(argv[1]) != L"--install-model")
            throw std::invalid_argument(
                "usage: llavon-ime-model-installer --install-model REVISION SHA256 SIZE");
        const std::wstring_view size_text(argv[4]);
        std::size_t consumed = 0;
        const auto size = std::stoull(std::wstring(size_text), &consumed);
        if (consumed != size_text.size())
            throw std::invalid_argument("invalid model size");
        install_model(argv[2], argv[3], size);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "model installation failed: " << error.what() << '\n';
        return 1;
    }
}
