#pragma once

#include "training_data_exchange.hpp"

#include <condition_variable>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace llavon::service {

struct TrainingDataActivity;

class TrainingDataLease final {
public:
    ~TrainingDataLease();
    TrainingDataLease(TrainingDataLease&&) noexcept;
    TrainingDataLease& operator=(TrainingDataLease&&) noexcept;
    TrainingDataLease(const TrainingDataLease&) = delete;
    TrainingDataLease& operator=(const TrainingDataLease&) = delete;
private:
    friend class TrainingDataWriter;
    explicit TrainingDataLease(std::shared_ptr<TrainingDataActivity> activity);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct RawCommitInputEntry {
    std::u16string reading;
    std::u16string output;
    bool manually_selected = false;
};

struct RawCommitEvent {
    std::u16string context;
    std::u16string answer;
    std::vector<RawCommitInputEntry> input;
    std::string session_id;
    std::uint64_t sequence = 0;
    std::string committed_at_utc;
};

struct TrainingDataItem {
    std::u16string event_id;
    std::u16string context;
    std::u16string answer;
    std::u16string reading;
    bool revice = false;
};

struct TrainingDataRecord {
    std::u16string event_id;
    std::u16string context;
    std::u16string answer;
    std::string padding_json;
    bool revice = false;
};

struct LoraTrainingRun {
    std::int64_t id = 0;
    std::int64_t parent_id = 0;
    std::string base_model_fingerprint;
    std::string base_model_revision;
    std::filesystem::path adapter_path;
    std::filesystem::path output_model_path;
    std::string completed_at_utc;
    std::size_t record_count = 0;
    std::size_t cumulative_record_count = 0;
    std::int64_t optimizer_steps = 0;
    std::int32_t rank = 0;
    double alpha = 0;
    double dropout = 0;
    std::u16string target_modules;
    std::string training_request_json;
};

struct LoraBaseModel {
    std::string fingerprint;
    std::string revision;
    std::filesystem::path output_model_path;
    std::string model_repository;
};

class TrainingDataWriter final {
public:
    explicit TrainingDataWriter(
        std::optional<std::filesystem::path> database_path = std::nullopt,
        std::chrono::steady_clock::duration staging_window =
            std::chrono::seconds(10));
    ~TrainingDataWriter();

    TrainingDataWriter(const TrainingDataWriter&) = delete;
    TrainingDataWriter& operator=(const TrainingDataWriter&) = delete;

    void enqueue(RawCommitEvent event);
    void discard_staged(std::string session_id, std::uint64_t sequence);
    struct ProtectionStatus { bool configured; bool enabled; };
    ProtectionStatus protection_status() const;
    void configure_password(std::string_view password);
    void set_recording_enabled(bool enabled);
    void reset_conversation_data();
    // Synchronous backend APIs. Call from a worker; returned JSON is plaintext.
    // An empty ID list exports all live rows, including excluded/trained rows.
    std::string export_training_data(
        std::string_view password,
        const std::vector<std::u16string>& event_ids = {}) const;
    // Replace the destination only after the complete UTF-8 JSON is written.
    void export_training_data_to_file(
        std::string_view password, const std::filesystem::path& destination) const;
    TrainingDataImportResult preview_training_data_import(
        std::string_view json, std::string_view password,
        const std::filesystem::path& tables_directory) const;
    TrainingDataImportResult import_training_data(
        std::string_view json, std::string_view password,
        const std::filesystem::path& tables_directory);
    // Hold from reading a training dataset until completion/cancellation.
    TrainingDataLease acquire_training_lease() const;
    std::size_t pending_count() const noexcept {
        return pending_count_.load(std::memory_order_acquire);
    }
    void set_pending_count_callback(std::function<void(std::size_t)> callback);
    // Without a password, only IDs and selection metadata are returned.
    std::vector<TrainingDataItem> pending_items(
        std::string_view password = {}, std::int64_t base_run_id = 0) const;
    std::vector<TrainingDataRecord> pending_records(
        const std::vector<std::u16string>& event_ids, std::string_view password = {},
        std::int64_t base_run_id = 0) const;
    std::size_t available_count(std::int64_t base_run_id) const;
    bool delete_pending(std::u16string_view event_id) noexcept;
    bool exclude_unselected(
        const std::vector<std::u16string>& selected_event_ids,
        const std::vector<std::u16string>& reviewed_event_ids) noexcept;
    std::optional<LoraTrainingRun> latest_lora_training_run() const;
    std::optional<LoraTrainingRun> latest_lora_training_run(
        std::string_view base_model_fingerprint) const;
    void set_active_base_model_fingerprint(std::string fingerprint);
    std::optional<LoraTrainingRun> lora_training_run(std::int64_t id) const;
    std::vector<LoraTrainingRun> lora_training_history() const noexcept;
    void register_lora_base_model(const LoraBaseModel& model,
                                  bool replace_existing = false);
    std::vector<LoraBaseModel> lora_base_models() const noexcept;
    // Assigns the first content identity to pre-fingerprint runs without
    // changing their IDs, ancestry, or commit associations.
    void migrate_legacy_base_model_fingerprint(std::string_view fingerprint);
    bool complete_lora_training(
        const LoraTrainingRun& run,
        const std::vector<std::u16string>& trained_event_ids) noexcept;
    const std::filesystem::path& database_path() const noexcept {
        return database_path_;
    }

private:
    struct QueuedOperation {
        enum class Kind { commit, discard, clear } kind = Kind::commit;
        RawCommitEvent event;
        std::string session_id;
        std::uint64_t sequence = 0;
        std::chrono::steady_clock::time_point queued_at;
        std::uint64_t generation = 0;
    };

    void worker_main() noexcept;
    void publish_pending_delta(std::ptrdiff_t delta) noexcept;
    void publish_latest_available_count() noexcept;
    std::filesystem::path database_path_;
    std::shared_ptr<TrainingDataActivity> training_activity_;
    mutable std::mutex protection_mutex_;
    std::atomic_bool recording_enabled_{false};
    std::atomic<std::uint64_t> generation_{0};
    std::mutex mutex_;
    std::condition_variable available_;
    std::deque<QueuedOperation> queue_;
    std::chrono::steady_clock::duration staging_window_;
    std::atomic<std::size_t> pending_count_{0};
    mutable std::mutex active_base_mutex_;
    std::string active_base_model_fingerprint_;
    std::mutex callback_mutex_;
    std::function<void(std::size_t)> pending_count_callback_;
    bool stopping_ = false;
    std::thread worker_;
};

}  // namespace llavon::service
