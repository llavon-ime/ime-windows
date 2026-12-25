#include "service/prediction_pipe_server.hpp"

#include <cstdio>
#include <future>
#include <functional>
#include <thread>

namespace {
std::function<void()> inference_fault = [] {};
}

// Replace model inference with deterministic candidates. The pipe handler,
// ClientSession, SessionLru and their coroutine lifetimes are production code.
namespace llavon::ime::core {
class Core::Impl {};
class Session::Impl {};
InferenceProvider default_inference_provider() noexcept { return InferenceProvider::llama_cpp; }
Core::Core(CoreConfig) : impl_(std::make_unique<Impl>()) {}
Core::~Core() = default;
InferenceRuntimeInfo Core::inference_runtime_info() const { return {}; }
bool Core::memory_supported() const { return false; }
void Core::set_memory_enabled(bool) {}
std::unique_ptr<Session> Core::create_session() const {
    return std::unique_ptr<Session>(new Session(std::make_unique<Session::Impl>()));
}
Session::Session(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Session::~Session() = default;
void Session::prefill(const std::u16string&) {}
void Session::commit(const std::u16string&) {}
std::vector<Prediction> Session::predict(
    const std::u16string&, const std::vector<PaddingEntry>& padding, WordBoundary) {
    inference_fault();
    std::vector<Prediction> predictions(padding.size());
    for (auto& prediction : predictions)
        prediction.candidates = {{U'她', 0.4F}, {U'它', 0.3F}, {U'他', 0.2F}, {U'牠', 0.1F}};
    return predictions;
}
}  // namespace llavon::ime::core

namespace llavon::service {
GpuActivityLease::Boost make_gpu_latency_boost(const ime::core::InferenceRuntimeInfo&) noexcept {
    return {};
}
void TrainingDataWriter::enqueue(RawCommitEvent) { throw std::logic_error("unexpected commit"); }
void TrainingDataWriter::discard_staged(std::string, std::uint64_t) {
    throw std::logic_error("unexpected discard");
}
}  // namespace llavon::service

namespace {
using namespace std::chrono_literals;
using namespace llavon::service::prediction_pipe;
using llavon::ipc::detail::UniqueHandle;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

class IoRunner final {
public:
    explicit IoRunner(asio::io_context& io) : io_(io), worker_([&io] { io.run(); }) {}
    ~IoRunner() { io_.stop(); worker_.join(); }
    IoRunner(const IoRunner&) = delete;
    IoRunner& operator=(const IoRunner&) = delete;
private:
    asio::io_context& io_;
    std::thread worker_;
};

UniqueHandle connect_client(const std::wstring& name) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        const HANDLE pipe = CreateFileW(name.c_str(), llavon::ipc::pipe_client_read_write_access,
            0, nullptr, OPEN_EXISTING, llavon::ipc::pipe_client_security_flags, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) return UniqueHandle(pipe);
        const auto error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PIPE_BUSY)
            throw std::runtime_error(std::format("connect test client: {}", error));
        std::this_thread::sleep_for(1ms);
    }
    throw std::runtime_error("test listener did not become available");
}

asio::awaitable<void> serve(llavon::ipc::PipeListener& listener,
    InferenceExecutor executor, std::shared_ptr<SessionLru> sessions) {
    auto accepted = co_await llavon::service::accept_pipe(listener);
    require(static_cast<bool>(accepted), "test listener cancelled");
    asio::windows::stream_handle stream(co_await asio::this_coro::executor);
    stream.assign(accepted.get());
    accepted.release();
    auto names = std::make_shared<llavon::service::CustomNameMatcher>(
        std::vector<llavon::service::CustomNameSetting>{});
    co_await handle_client(std::move(stream), std::move(executor), std::move(sessions),
        std::move(names), {}, "prediction-test", 1);
}

template <typename T>
void send(HANDLE pipe, const T& value) {
    DWORD written = 0;
    require(WriteFile(pipe, &value, sizeof(value), &written, nullptr) && written == sizeof(value),
        "write prediction request");
}

template <typename T>
T receive(HANDLE pipe) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        DWORD available = 0;
        require(PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) != FALSE,
            "prediction server disconnected");
        if (available >= sizeof(T)) {
            T value{};
            DWORD read = 0;
            require(ReadFile(pipe, &value, sizeof(value), &read, nullptr) && read == sizeof(value),
                "read prediction response");
            return value;
        }
        std::this_thread::sleep_for(1ms);
    }
    throw std::runtime_error("prediction response timed out");
}

void send_prediction_request(HANDLE pipe) {
    send(pipe, static_cast<std::uint8_t>(PipeCommand::Predict));
    send(pipe, std::uint32_t{0});  // Empty context.
    send(pipe, std::uint32_t{1});  // One reading.
    send(pipe, std::uint8_t{0});
    send(pipe, std::uint32_t{2});
    send(pipe, u'ㄊ');
    send(pipe, u'ㄚ');
}

void predict(HANDLE pipe, bool enabled) {
    send_prediction_request(pipe);
    require(receive<std::uint32_t>(pipe) == 1, "missing prediction");
    require(receive<std::uint32_t>(pipe) == 4, "candidate count changed");
    const std::u32string expected = enabled ? U"他她它牠" : U"她它他牠";
    for (const auto character : expected)
        require(receive<char32_t>(pipe) == character, "wrong candidate order");
}

class VulkanCategory final : public std::error_category {
public:
    const char* name() const noexcept override { return "vk::Result"; }
    std::string message(int) const override { return "test device lost"; }
};

DWORD run_device_lost_child() {
    std::wstring executable(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    require(length != 0 && length < executable.size(), "test executable path");
    executable.resize(length);
    std::wstring command = L"\"" + executable + L"\" --device-lost";
    STARTUPINFOW startup{.cb = sizeof(startup)};
    PROCESS_INFORMATION process{};
    require(CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
        &startup, &process) != FALSE, "start device-lost child");
    const UniqueHandle thread(process.hThread);
    const UniqueHandle child(process.hProcess);
    if (WaitForSingleObject(child.get(), 10000) != WAIT_OBJECT_0) {
        TerminateProcess(child.get(), 1);
        throw std::runtime_error("service survived device loss");
    }
    DWORD exit_code = 0;
    require(GetExitCodeProcess(child.get(), &exit_code) != FALSE, "device-lost exit code");
    return exit_code;
}
}  // namespace

int main(int argc, char* argv[]) try {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    const bool device_lost = argc == 2 && std::string_view(argv[1]) == "--device-lost";
    const auto name = std::format(L"\\\\.\\pipe\\llavon-prediction-test-{}", GetCurrentProcessId());
    llavon::ipc::PipeListener listener(name, PIPE_ACCESS_DUPLEX, 4096);
    asio::io_context io;
    asio::thread_pool inference(1);
    auto core = std::make_shared<llavon::ime::core::Core>(llavon::ime::core::CoreConfig{});
    auto sessions = std::make_shared<SessionLru>(inference.get_executor(), std::move(core), false);
    auto finished = asio::co_spawn(io, serve(listener, inference.get_executor(), sessions), asio::use_future);
    const IoRunner runner(io);
    auto client = connect_client(name);
    if (device_lost) {
        static const VulkanCategory category;
        inference_fault = [] { throw std::system_error(VK_ERROR_DEVICE_LOST, category); };
        send_prediction_request(client.get());
        receive<std::uint32_t>(client.get());
        throw std::runtime_error("device loss was answered as a prediction");
    }
    inference_fault = [] { throw std::runtime_error("test inference failure"); };
    send_prediction_request(client.get());
    require(receive<std::uint32_t>(client.get()) == 0, "ordinary failure must return no predictions");
    inference_fault = [] {};
    for (const bool enabled : {false, true, false, true}) {
        auto applied = std::make_shared<std::promise<void>>();
        auto ready = applied->get_future();
        asio::post(inference, [sessions, enabled, applied] {
            sessions->set_pronoun_variant_preference(enabled);
            applied->set_value();
        });
        require(ready.wait_for(5s) == std::future_status::ready, "preference update timed out");
        ready.get();
        for (unsigned repeat = 0; repeat < 3; ++repeat) predict(client.get(), enabled);
    }
    client.reset();
    require(finished.wait_for(5s) == std::future_status::ready, "client cleanup timed out");
    finished.get();
    inference.join();
    require(run_device_lost_child() == llavon::service::device_lost_exit_code,
        "device loss must terminate the service");
    std::puts("PASS: device loss terminates; 12 actual Predict requests with preference toggles and client cleanup");
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
