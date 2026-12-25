#pragma once

#if defined(_WIN32)

#include <windows.h>
#include <winrt/Windows.Foundation.h>

#include <asio.hpp>
#include <ime-core/core.hpp>
#include <llavon-ipc/pipe_security.hpp>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <future>
#include <iostream>
#include <list>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "candidate_pipe_server.hpp"
#include "custom_name_matcher.hpp"
#include "device_lost.hpp"
#include "gpu_latency_boost.hpp"
#include "prediction_ranking.hpp"
#include "training_data_writer.hpp"

namespace llavon::service {

namespace prediction_pipe {

inline constexpr const wchar_t* pipe_base_name = L"llavon-ime";

inline constexpr std::uint32_t maximum_context_length = 4096;
inline constexpr std::uint32_t maximum_entry_count = 1024;
inline constexpr std::uint32_t maximum_entry_length = 1024;

enum class PipeCommand : uint8_t {
    Predict = 1,
    ToggleInputMode = 2,
    GetInputMode = 3,
    Ready = 4,
    RecordCommit = 5,
    DiscardLastCommit = 6,
    Prefill = 7,
};

enum class InputMode : uint8_t {
    Chinese = 0,
    English = 1,
};

enum class ServicePriority {
    Normal,
    AboveNormal,
    High,
    Realtime,
};

inline std::atomic<InputMode> g_input_mode{InputMode::Chinese};

inline InputMode current_input_mode() {
    return g_input_mode.load(std::memory_order_relaxed);
}

inline InputMode toggle_input_mode() {
    InputMode current = current_input_mode();
    while (true) {
        const InputMode next = current == InputMode::Chinese ? InputMode::English : InputMode::Chinese;
        if (g_input_mode.compare_exchange_weak(current, next, std::memory_order_relaxed)) {
            return next;
        }
    }
}

inline ServicePriority selected_service_priority() {
    char env[32]{};
    const DWORD len = GetEnvironmentVariableA("LLAVON_IME_SERVICE_PRIORITY", env, static_cast<DWORD>(sizeof(env)));
    if (len == 0 || len >= sizeof(env)) {
        return ServicePriority::High;
    }

    const std::string_view value(env, len);
    if (value == "normal") {
        return ServicePriority::Normal;
    }
    if (value == "above_normal" || value == "above-normal") {
        return ServicePriority::AboveNormal;
    }
    if (value == "realtime" || value == "real-time") {
        return ServicePriority::Realtime;
    }
    return ServicePriority::High;
}

inline const char* priority_name(ServicePriority priority) {
    switch (priority) {
        case ServicePriority::Normal:
            return "normal";
        case ServicePriority::AboveNormal:
            return "above_normal";
        case ServicePriority::Realtime:
            return "realtime";
        case ServicePriority::High:
        default:
            return "high";
    }
}

inline void configure_thread_priority(ServicePriority priority) {
    int thread_priority = THREAD_PRIORITY_HIGHEST;
    switch (priority) {
        case ServicePriority::Normal:
            thread_priority = THREAD_PRIORITY_NORMAL;
            break;
        case ServicePriority::AboveNormal:
            thread_priority = THREAD_PRIORITY_ABOVE_NORMAL;
            break;
        case ServicePriority::Realtime:
            thread_priority = THREAD_PRIORITY_TIME_CRITICAL;
            break;
        case ServicePriority::High:
        default:
            thread_priority = THREAD_PRIORITY_HIGHEST;
            break;
    }

    if (!SetThreadPriority(GetCurrentThread(), thread_priority)) {
        std::cerr << "[WARN] SetThreadPriority failed: " << GetLastError() << std::endl;
    }
}

inline void configure_windows_scheduling(ServicePriority priority) {
    DWORD priority_class = HIGH_PRIORITY_CLASS;
    switch (priority) {
        case ServicePriority::Normal:
            priority_class = NORMAL_PRIORITY_CLASS;
            break;
        case ServicePriority::AboveNormal:
            priority_class = ABOVE_NORMAL_PRIORITY_CLASS;
            break;
        case ServicePriority::Realtime:
            priority_class = REALTIME_PRIORITY_CLASS;
            break;
        case ServicePriority::High:
        default:
            priority_class = HIGH_PRIORITY_CLASS;
            break;
    }

    if (!SetPriorityClass(GetCurrentProcess(), priority_class)) {
        std::cerr << "[WARN] SetPriorityClass failed: " << GetLastError() << std::endl;
    }
    configure_thread_priority(priority);

    PROCESS_POWER_THROTTLING_STATE throttling{};
    throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    throttling.StateMask = 0;
    if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof(throttling))) {
        std::cerr << "[WARN] disabling process power throttling failed: " << GetLastError() << std::endl;
    }
}

inline asio::awaitable<bool> read_exact(asio::windows::stream_handle& pipe, void* buf, size_t size) {
    size_t total = 0;
    while (total < size) {
        auto [ec, n] = co_await pipe.async_read_some(
            asio::buffer(static_cast<char*>(buf) + total, size - total), asio::as_tuple(asio::use_awaitable));
        if (ec || n == 0) co_return false;
        total += n;
    }
    co_return true;
}

template <typename T>
inline asio::awaitable<bool> read_val(asio::windows::stream_handle& pipe, T& val) {
    co_return co_await read_exact(pipe, &val, sizeof(T));
}

inline asio::awaitable<bool> write_exact(asio::windows::stream_handle& pipe, const void* buf, size_t size) {
    size_t total = 0;
    while (total < size) {
        auto [ec, n] = co_await pipe.async_write_some(
            asio::buffer(static_cast<const char*>(buf) + total, size - total), asio::as_tuple(asio::use_awaitable));
        if (ec) co_return false;
        total += n;
    }
    co_return true;
}

inline asio::awaitable<bool> read_utf16_string(
    asio::windows::stream_handle& pipe, std::u16string& value,
    std::uint32_t maximum_length) {
    std::uint32_t length = 0;
    if (!co_await read_val(pipe, length) || length > maximum_length) co_return false;
    value.resize(length);
    if (length > 0 &&
        !co_await read_exact(pipe, value.data(), length * sizeof(char16_t))) {
        co_return false;
    }
    co_return true;
}

inline std::string new_collection_session_id() {
    try {
        const auto value = winrt::Windows::Foundation::GuidHelper::CreateNewGuid();
        return std::format(
            "{:08x}-{:04x}-{:04x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
            value.Data1, value.Data2, value.Data3, value.Data4[0], value.Data4[1],
            value.Data4[2], value.Data4[3], value.Data4[4], value.Data4[5],
            value.Data4[6], value.Data4[7]);
    } catch (const winrt::hresult_error&) {
        return std::format("{}-{}", GetCurrentProcessId(), GetTickCount64());
    }
}

inline std::string utc_timestamp() {
    const auto now = std::chrono::floor<std::chrono::milliseconds>(
        std::chrono::system_clock::now());
    return std::format("{:%FT%T}Z", now);
}

template <typename T>
inline asio::awaitable<bool> write_val(asio::windows::stream_handle& pipe, const T& val) {
    co_return co_await write_exact(pipe, &val, sizeof(T));
}

inline asio::awaitable<bool> read_padding(
    asio::windows::stream_handle& pipe,
    std::vector<llavon::ime::core::PaddingEntry>& entries) {
    uint32_t count = 0;
    if (!co_await read_val(pipe, count) || count > maximum_entry_count) co_return false;

    entries.reserve(count);
    for (uint32_t i = 0; i < count; i++) {
        uint8_t type = 0;
        if (!co_await read_val(pipe, type) || type > 1) co_return false;

        llavon::ime::core::PaddingEntry e;
        if (type == 0) {
            if (!co_await read_utf16_string(pipe, e.bopomofo, maximum_entry_length)) {
                co_return false;
            }
            e.chosen = false;
        } else {
            if (!co_await read_val(pipe, e.chosen_char) || e.chosen_char > U'\U0010FFFF') {
                co_return false;
            }
            e.chosen = true;
        }
        entries.push_back(std::move(e));
    }
    co_return true;
}

inline asio::awaitable<void> write_response(asio::windows::stream_handle& pipe,
                                            const std::vector<llavon::ime::core::Prediction>& results) {
    uint32_t count = static_cast<uint32_t>(results.size());
    if (!co_await write_val(pipe, count)) co_return;

    for (auto& r : results) {
        uint32_t nc = static_cast<uint32_t>(r.candidates.size());
        if (!co_await write_val(pipe, nc)) co_return;
        for (auto& [c, _] : r.candidates) {
            if (!co_await write_val(pipe, c)) co_return;
        }
    }
}

inline asio::awaitable<void> write_input_mode(asio::windows::stream_handle& pipe, InputMode mode) {
    const uint8_t raw_mode = static_cast<uint8_t>(mode);
    co_await write_val(pipe, raw_mode);
}

class SessionLru final {
public:
    using ClientId = std::uint64_t;
    static constexpr std::size_t capacity = 1;

    SessionLru(asio::any_io_executor executor, std::shared_ptr<llavon::ime::core::Core> core,
               bool gpu_boost_enabled, bool prefer_non_pronoun_variants = false,
               bool memory_enabled = false)
        : core_(std::move(core)), gpu_activity_(std::move(executor)),
          gpu_boost_enabled_(gpu_boost_enabled),
          prefer_non_pronoun_variants_(prefer_non_pronoun_variants),
          memory_enabled_(memory_enabled) {
        if (!core_) {
            throw std::invalid_argument("inference core is required");
        }
        gpu_activity_.set_enabled(gpu_boost_enabled_);
        if (gpu_boost_enabled_) {
            gpu_activity_.set_backend(make_gpu_latency_boost(core_->inference_runtime_info()));
            boost_backend_initialized_ = true;
        }
    }

    llavon::ime::core::InferenceRuntimeInfo replace_core(
        llavon::ime::core::CoreConfig config) {
        config.memory_enabled = memory_enabled_;
        auto replacement =
            std::make_shared<llavon::ime::core::Core>(std::move(config));
        sessions_.clear();
        idle_.clear();
        recency_.clear();
        core_ = std::move(replacement);
        // Restore the previous GPU and stop its driver worker before replacement.
        gpu_activity_.set_backend({});
        gpu_activity_.set_backend(gpu_boost_enabled_
            ? make_gpu_latency_boost(core_->inference_runtime_info())
            : GpuActivityLease::Boost{});
        boost_backend_initialized_ = gpu_boost_enabled_;
        return core_->inference_runtime_info();
    }

    void set_gpu_boost_enabled(bool enabled) {
        if (enabled && !boost_backend_initialized_) {
            gpu_activity_.set_backend(make_gpu_latency_boost(core_->inference_runtime_info()));
            boost_backend_initialized_ = true;
        }
        gpu_boost_enabled_ = enabled;
        gpu_activity_.set_enabled(enabled);
    }

    void set_pronoun_variant_preference(bool enabled) noexcept {
        prefer_non_pronoun_variants_ = enabled;
    }

    bool prefer_non_pronoun_variants() const noexcept {
        return prefer_non_pronoun_variants_;
    }

    void set_memory_enabled(bool enabled) {
        memory_enabled_ = enabled;
        core_->set_memory_enabled(enabled);
    }

    bool memory_supported() const {
        return core_->memory_supported();
    }

    void ready() noexcept {
        gpu_activity_.activate();
    }

    llavon::ime::core::Session& acquire(ClientId client_id) {
        if (!core_) {
            throw std::runtime_error("inference core is not loaded");
        }
        ready();
        const auto existing = sessions_.find(client_id);
        if (existing != sessions_.end()) {
            recency_.splice(recency_.begin(), recency_, existing->second.recency);
            return *existing->second.session;
        }

        std::unique_ptr<llavon::ime::core::Session> session;
        if (!idle_.empty()) {
            session = std::move(idle_.back());
            idle_.pop_back();
        } else if (sessions_.size() < capacity) {
            session = core_->create_session();
        } else {
            const ClientId evicted_client_id = recency_.back();
            recency_.pop_back();
            auto evicted = sessions_.find(evicted_client_id);
            session = std::move(evicted->second.session);
            sessions_.erase(evicted);
            std::clog << "[SRV] reassigned LRU inference context from client="
                      << evicted_client_id << " to client=" << client_id << '\n';
        }

        recency_.push_front(client_id);
        const auto [inserted, ok] = sessions_.emplace(
            client_id, Entry{std::move(session), recency_.begin()});
        if (!ok) {
            recency_.pop_front();
            throw std::logic_error("failed to insert inference context into LRU");
        }
        return *inserted->second.session;
    }

    void erase(ClientId client_id) noexcept {
        const auto existing = sessions_.find(client_id);
        if (existing == sessions_.end()) {
            return;
        }
        recency_.erase(existing->second.recency);
        auto session = std::move(existing->second.session);
        sessions_.erase(existing);
        idle_.push_back(std::move(session));
    }

    void release_gpu_activity() noexcept {
        gpu_activity_.set_backend({});
    }

private:
    struct Entry {
        std::unique_ptr<llavon::ime::core::Session> session;
        std::list<ClientId>::iterator recency;
    };

    // SessionLru is confined to the prediction server's single inference thread.
    std::shared_ptr<llavon::ime::core::Core> core_;
    GpuActivityLease gpu_activity_;
    bool gpu_boost_enabled_ = true;
    bool prefer_non_pronoun_variants_ = false;
    bool memory_enabled_ = false;
    bool boost_backend_initialized_ = false;
    std::list<ClientId> recency_;
    std::unordered_map<ClientId, Entry> sessions_;
    std::vector<std::unique_ptr<llavon::ime::core::Session>> idle_;
};

using InferenceExecutor = asio::thread_pool::executor_type;

inline asio::awaitable<void> invoke_ready(std::shared_ptr<SessionLru> sessions) {
    sessions->ready();
    co_return;
}

template <typename F>
using SessionResult = std::invoke_result_t<F&, llavon::ime::core::Session&>;

template <typename F>
inline asio::awaitable<SessionResult<F>> invoke_with_session(
    std::shared_ptr<SessionLru> sessions, SessionLru::ClientId client_id, F f) {
    try {
        co_return f(sessions->acquire(client_id));
    } catch (const std::system_error& error) {
        if (is_device_lost(error.code())) crash_on_device_lost(error);
        throw;
    }
}

class ClientSession final {
public:
    ClientSession(InferenceExecutor inference, std::shared_ptr<SessionLru> sessions,
                  SessionLru::ClientId client_id)
        : inference_(std::move(inference)), sessions_(std::move(sessions)),
          client_id_(client_id) {}

    ~ClientSession() {
        try {
            asio::post(inference_, [sessions = std::move(sessions_), client_id = client_id_] {
                sessions->erase(client_id);
            });
        } catch (const std::exception& e) {
            std::cerr << "[ERR] release inference context: " << e.what() << std::endl;
        }
    }

    ClientSession(const ClientSession&) = delete;
    ClientSession& operator=(const ClientSession&) = delete;

    asio::awaitable<void> ready() {
        co_await asio::co_spawn(inference_, invoke_ready(sessions_), asio::use_awaitable);
    }

    template <typename F>
    asio::awaitable<SessionResult<F>> run(F f) {
        co_return co_await asio::co_spawn(
            inference_, invoke_with_session(sessions_, client_id_, std::move(f)),
            asio::use_awaitable);
    }

private:
    InferenceExecutor inference_;
    std::shared_ptr<SessionLru> sessions_;
    SessionLru::ClientId client_id_;
};

inline asio::awaitable<void> handle_client(
    asio::windows::stream_handle pipe,
    InferenceExecutor inference,
    std::shared_ptr<SessionLru> sessions,
    std::shared_ptr<CustomNameMatcher> custom_names,
    std::shared_ptr<TrainingDataWriter> training_data,
    std::string collection_session_id,
    SessionLru::ClientId client_id) {
    // The prediction callback below also owns sessions; keep this shared owner
    // alive instead of capturing a moved-from shared_ptr on every Predict.
    ClientSession client_session(std::move(inference), sessions, client_id);
    std::uint64_t latest_commit_token = 0;

    while (true) {
        uint8_t raw_command = 0;
        if (!co_await read_val(pipe, raw_command)) break;

        const auto command = static_cast<PipeCommand>(raw_command);
        if (command == PipeCommand::ToggleInputMode) {
            const InputMode mode = toggle_input_mode();
            std::clog << "[SRV] input mode: " << (mode == InputMode::Chinese ? "Chinese" : "English") << '\n';
            co_await write_input_mode(pipe, mode);
            continue;
        }

        if (command == PipeCommand::GetInputMode) {
            co_await write_input_mode(pipe, current_input_mode());
            continue;
        }

        if (command == PipeCommand::Ready) {
            std::uint8_t ok = 0;
            try {
                // Boost only: do not acquire a session or run a synthetic decode.
                co_await client_session.ready();
                ok = 1;
            } catch (const std::exception& e) {
                std::cerr << "[ERR] ready: " << e.what() << std::endl;
            }
            co_await write_val(pipe, ok);
            continue;
        }

        if (command == PipeCommand::Prefill) {
            std::u16string context;
            if (!co_await read_utf16_string(pipe, context, maximum_context_length)) break;
            try {
                co_await client_session.run(
                    [context = std::move(context)](llavon::ime::core::Session& session) {
                        session.prefill(context);
                    });
            } catch (const std::exception& e) {
                std::cerr << "[ERR] prefill: " << e.what() << std::endl;
            }
            continue;
        }

        if (command == PipeCommand::RecordCommit) {
            constexpr std::uint32_t maximum_answer_length = 1024;
            RawCommitEvent event;
            std::uint64_t commit_token = 0;
            if (!co_await read_val(pipe, commit_token) || commit_token == 0 ||
                commit_token <= latest_commit_token ||
                !co_await read_utf16_string(
                    pipe, event.context, maximum_context_length) ||
                !co_await read_utf16_string(
                    pipe, event.answer, maximum_answer_length)) {
                break;
            }

            std::uint32_t count = 0;
            if (!co_await read_val(pipe, count) || count == 0 ||
                count > maximum_entry_count) {
                break;
            }
            event.input.reserve(count);
            bool valid = true;
            for (std::uint32_t index = 0; index < count; ++index) {
                RawCommitInputEntry entry;
                std::uint8_t manually_selected = 0;
                if (!co_await read_utf16_string(
                        pipe, entry.reading, maximum_entry_length) ||
                    !co_await read_utf16_string(
                        pipe, entry.output, maximum_entry_length) ||
                    entry.output.empty() ||
                    !co_await read_val(pipe, manually_selected) ||
                    manually_selected > 1) {
                    valid = false;
                    break;
                }
                entry.manually_selected = manually_selected != 0;
                event.input.push_back(std::move(entry));
            }
            if (!valid) break;

            auto committed = event.context + event.answer;
            event.session_id = collection_session_id;
            event.sequence = commit_token;
            event.committed_at_utc = utc_timestamp();
            training_data->enqueue(std::move(event));
            latest_commit_token = commit_token;
            try {
                co_await client_session.run(
                    [committed = std::move(committed)](llavon::ime::core::Session& session) {
                        session.commit(committed);
                    });
            } catch (const std::exception& e) {
                std::cerr << "[ERR] commit: " << e.what() << std::endl;
            }
            continue;
        }

        if (command == PipeCommand::DiscardLastCommit) {
            std::uint64_t commit_token = 0;
            if (!co_await read_val(pipe, commit_token)) break;
            if (commit_token == latest_commit_token) {
                training_data->discard_staged(
                    collection_session_id, commit_token);
            }
            continue;
        }

        if (command != PipeCommand::Predict) {
            std::cerr << "[ERR] unknown pipe command: " << static_cast<int>(raw_command) << std::endl;
            break;
        }

        std::u16string context;
        if (!co_await read_utf16_string(pipe, context, maximum_context_length)) break;

        std::vector<llavon::ime::core::PaddingEntry> padding;
        if (!co_await read_padding(pipe, padding)) break;
        if (padding.empty() && context.empty()) break;
        const auto custom_name_replacements = custom_names->apply(padding);

        std::vector<llavon::ime::core::Prediction> results;
        bool ok = false;
        try {
            results = co_await client_session.run(
                [context = std::move(context), padding = std::move(padding), sessions](
                    llavon::ime::core::Session& session) {
                    auto predictions = session.predict(context, padding);
                    if (sessions->prefer_non_pronoun_variants())
                        apply_pronoun_variant_preference(predictions);
                    return predictions;
                });
            for (std::size_t index = 0;
                 index < results.size() && index < custom_name_replacements.size(); ++index) {
                if (custom_name_replacements[index]) {
                    results[index].candidates = {
                        {*custom_name_replacements[index], 1.0F},
                    };
                }
            }
            ok = true;
        } catch (const std::exception& e) {
            std::cerr << "[ERR] predict: " << e.what() << std::endl;
        }
        if (ok) {
            co_await write_response(pipe, results);
        } else {
            uint32_t zero = 0;
            co_await write_val(pipe, zero);
        }
    }
}

inline asio::awaitable<void> listener(
    InferenceExecutor inference,
    std::shared_ptr<SessionLru> sessions,
    std::shared_ptr<CustomNameMatcher> custom_names,
    std::shared_ptr<TrainingDataWriter> training_data) {
    auto executor = co_await asio::this_coro::executor;
    SessionLru::ClientId next_client_id = 1;

    const auto pipe_name = llavon::ipc::session_pipe_name(pipe_base_name);
    ipc::PipeListener pipe_listener(pipe_name, PIPE_ACCESS_DUPLEX);

    while (true) {
        try {
            auto pipe = co_await accept_pipe(pipe_listener);
            if (!pipe) co_return;
            std::clog << "[SRV] client connected\n";
            asio::windows::stream_handle stream(executor);
            stream.assign(pipe.get());
            pipe.release();
            const SessionLru::ClientId client_id = next_client_id++;
            co_spawn(executor,
                     handle_client(std::move(stream), inference, sessions, custom_names,
                                   training_data, new_collection_session_id(), client_id),
                     asio::detached);
            continue;
        } catch (const std::exception& error) {
            std::cerr << "[IPC] prediction listener error; retrying: " << error.what() << '\n';
        } catch (...) {
            std::cerr << "[IPC] prediction listener error; retrying\n";
        }
        if (!co_await pipe_retry_delay()) co_return;
    }
}

}  // namespace prediction_pipe

class PredictionPipeServer final {
public:
    PredictionPipeServer(std::shared_ptr<llavon::ime::core::Core> core,
        candidate::CandidateUi& candidate_ui, std::shared_ptr<CustomNameMatcher> custom_names,
        std::shared_ptr<TrainingDataWriter> training_data,
        bool gpu_boost_enabled = true, bool prefer_non_pronoun_variants = false,
        bool memory_enabled = false)
        : memory_supported_(core && core->memory_supported()),
          sessions_(std::make_shared<prediction_pipe::SessionLru>(
              inference_.get_executor(), std::move(core), gpu_boost_enabled,
              prefer_non_pronoun_variants, memory_enabled)),
          candidate_ui_(candidate_ui), custom_names_(std::move(custom_names)),
          training_data_(std::move(training_data)) {
        if (!custom_names_ || !training_data_) {
            throw std::invalid_argument("prediction server dependencies are required");
        }
    }

    const char* name() const {
        return "prediction-pipe";
    }

    llavon::ime::core::InferenceRuntimeInfo replace_core(
        llavon::ime::core::CoreConfig config) {
        if (!accepting_reloads_.load(std::memory_order_acquire)) {
            throw std::runtime_error("prediction server is not accepting model reloads");
        }

        auto completion =
            std::make_shared<std::promise<llavon::ime::core::InferenceRuntimeInfo>>();
        auto result = completion->get_future();
        asio::post(inference_,
                   [sessions = sessions_, config = std::move(config), completion,
                    &supported = memory_supported_]() mutable {
                       try {
                           auto runtime = sessions->replace_core(std::move(config));
                           supported.store(sessions->memory_supported(), std::memory_order_release);
                           completion->set_value(std::move(runtime));
                       } catch (...) {
                           completion->set_exception(std::current_exception());
                       }
                   });
        while (result.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready) {
            if (!accepting_reloads_.load(std::memory_order_acquire)) {
                throw std::runtime_error("prediction server stopped during model reload");
            }
        }
        return result.get();
    }

    void set_pronoun_variant_preference(bool enabled) {
        asio::post(inference_, [sessions = sessions_, enabled] {
            sessions->set_pronoun_variant_preference(enabled);
        });
    }

    void set_memory_enabled(bool enabled) {
        asio::post(inference_, [sessions = sessions_, enabled] {
            sessions->set_memory_enabled(enabled);
        });
    }

    bool memory_supported() const noexcept {
        return memory_supported_.load(std::memory_order_acquire);
    }

    void set_gpu_boost_enabled(bool enabled) {
        asio::post(inference_, [sessions = sessions_, enabled] {
            sessions->set_gpu_boost_enabled(enabled);
        });
    }

    std::vector<TrainingDataItem> pending_training_data() const {
        return training_data_->pending_items();
    }


    bool exclude_unselected_training_data(
        const std::vector<std::u16string>& selected_event_ids,
        const std::vector<std::u16string>& reviewed_event_ids) noexcept {
        return training_data_->exclude_unselected(
            selected_event_ids, reviewed_event_ids);
    }

    std::shared_ptr<TrainingDataWriter> training_data_writer() const noexcept {
        return training_data_;
    }

    void stop() noexcept {
        accepting_reloads_.store(false, std::memory_order_release);
        io_ctx_.stop();
    }

    int run() {
        SetConsoleOutputCP(65001);
        const auto priority = prediction_pipe::selected_service_priority();
        prediction_pipe::configure_windows_scheduling(priority);
        std::clog << "[SRV] service priority: " << prediction_pipe::priority_name(priority) << '\n';
        std::clog << "[SRV] engine backend: llama\n";

        std::clog << "[SRV] model loaded\n";

        asio::post(inference_, [priority] {
            prediction_pipe::configure_thread_priority(priority);
        });

        CandidatePipeServer candidate_pipe(candidate_ui_);
        co_spawn(io_ctx_,
                 prediction_pipe::listener(
                     inference_.get_executor(), sessions_, custom_names_, training_data_),
                 asio::detached);
        co_spawn(io_ctx_, candidate_pipe.listen(), asio::detached);
        io_ctx_.run();
        accepting_reloads_.store(false, std::memory_order_release);
        // Release on the inference thread even when stop() prevented the idle
        // timer from running and outstanding clients still retain sessions_.
        asio::post(inference_, [sessions = sessions_] {
            sessions->release_gpu_activity();
        });
        inference_.join();

        return 0;
    }

private:
    asio::thread_pool inference_{1};
    asio::io_context io_ctx_;
    std::atomic<bool> memory_supported_;
    std::shared_ptr<prediction_pipe::SessionLru> sessions_;
    candidate::CandidateUi& candidate_ui_;
    std::shared_ptr<CustomNameMatcher> custom_names_;
    std::shared_ptr<TrainingDataWriter> training_data_;
    std::atomic<bool> accepting_reloads_{true};
};

}  // namespace llavon::service

#endif
