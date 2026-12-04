#include "service/training_data_writer.hpp"
#include "service/training_data_exchange_codec.hpp"
#include "service/training_database.hpp"
#include "service/lora_dataset_builder.hpp"

#include <rfl/json.hpp>
#include <utf8/cpp20.h>
#include <windows.h>

#include <algorithm>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <source_location>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

using namespace llavon::service;
namespace exchange = llavon::service::training_exchange;
namespace db = llavon::service::training_database;

namespace {

constexpr std::string_view password = "exchange-test-password";
const std::filesystem::path tables_directory = LLAVON_TEST_TABLES_DIR;

void require(bool condition, std::string_view description,
             const std::source_location location = std::source_location::current()) {
    if (!condition) throw std::runtime_error(std::string(description) + " (line " +
                                            std::to_string(location.line()) + ")");
}

template <typename Exception = std::exception, typename Function>
void rejects(Function&& function, std::string_view description) {
    bool rejected = false;
    try { std::forward<Function>(function)(); }
    catch (const Exception&) { rejected = true; }
    require(rejected, description);
}

class Fixture final {
public:
    Fixture() : root_(std::filesystem::temp_directory_path() / ("llavon-exchange-" + exchange::random_id())),
                path(root_ / "commits.sqlite3") {
        std::filesystem::create_directory(root_);
        writer = std::make_unique<TrainingDataWriter>(path);
        writer->configure_password(password);
    }
    ~Fixture() {
        writer.reset();
        std::error_code error;
        // Only this fixture's uniquely named directory may be removed.
        if (root_.parent_path() == std::filesystem::temp_directory_path() &&
            root_.filename().string().starts_with("llavon-exchange-")) {
            std::filesystem::remove_all(root_, error);
        }
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;

    void seed(std::string_view id, std::string_view answer = "公園",
              std::string_view padding = R"([{"syllable":"ㄍㄨㄥ","tone":1},{"syllable":"ㄩㄢ","tone":2}])") {
        db::Database database(path);
        const auto parameters = db::read_parameters(database);
        db::Statement insert(database.get(),
            "INSERT INTO training_commits(event_id,schema_version,context,answer,padding_json,reading,"
            "revice,committed_at_utc) VALUES(?,2,?,?,?,?,0,'2026-11-24T00:00:00Z')");
        insert.bind_text(1, id);
        const auto seal = [&](int index, std::string_view text, const char* field) {
            insert.bind_text(index, commit_crypto::seal(text, std::string(id) + "/" + field, parameters));
        };
        seal(2, "我們明天一起去", "context");
        seal(3, answer, "answer");
        seal(4, padding, "padding_json");
        seal(5, exchange::display_reading(exchange::parse_padding(padding)), "reading");
        insert.execute();
    }

    exchange::Document document(const std::vector<std::u16string>& ids = {}) {
        return exchange::parse_document(writer->export_training_data(password, ids));
    }

    TrainingDataImportResult apply(const exchange::Document& document) {
        return writer->import_training_data(rfl::json::write(document), password, tables_directory);
    }

    std::int64_t scalar(const char* sql) const {
        db::Database database(path);
        db::Statement select(database.get(), sql);
        require(select.next(), "scalar query produced a row");
        return sqlite3_column_int64(select.get(), 0);
    }

    std::string field(std::string_view id, const char* field_name, bool encrypted = true) const {
        db::Database database(path);
        const auto sql = std::string("SELECT ") + field_name + " FROM training_commits WHERE event_id=?";
        db::Statement select(database.get(), sql.c_str());
        select.bind_text(1, id);
        require(select.next(), "record exists");
        auto value = db::column_text(select.get(), 0);
        if (!encrypted) return value;
        auto parameters = db::read_parameters(database);
        commit_crypto::PrivateKey key;
        commit_crypto::derive(password, parameters, key, true);
        return commit_crypto::open(value, std::string(id) + "/" + field_name, parameters, key);
    }

    void execute(const char* sql) const { db::Database(path).execute(sql); }

    LoraTrainingRun train(std::u16string id) {
        LoraTrainingRun run{.base_model_fingerprint = std::string(64, '1'),
                            .base_model_revision = "exchange-test", .adapter_path = root_ / "adapter",
                            .output_model_path = root_ / "model.gguf",
                            .completed_at_utc = "2026-11-24T00:00:00Z", .record_count = 1,
                            .cumulative_record_count = 1, .optimizer_steps = 1, .rank = 8,
                            .alpha = 16, .target_modules = u"q_proj,v_proj", .training_request_json = "{}"};
        require(writer->complete_lora_training(run, {std::move(id)}), "training association created");
        return *writer->latest_lora_training_run();
    }

private:
    std::filesystem::path root_;
public:
    std::filesystem::path path;
    std::unique_ptr<TrainingDataWriter> writer;
};

void round_trip_and_explicit_actions() {
    Fixture fixture;
    fixture.seed("keep");
    fixture.seed("modify");
    fixture.seed("delete");
    fixture.seed("omitted");
    auto document = fixture.document();
    require(document.records.size() == 4, "all live records exported");
    for (const auto& record : document.records) require(record.action == "keep", "export defaults to keep");
    const auto retained_ciphertext = fixture.field("keep", "answer", false);
    const auto unmodified_ciphertext = fixture.field("modify", "context", false);
    std::erase_if(document.records, [](const auto& record) { return record.event_id == "omitted"; });
    document.records[1].action = "modify";
    document.records[1].content.context = "修改後的前文";
    document.records[1].content.answer = "公A😀";
    document.records[1].content.padding = exchange::parse_padding(
        R"([{"syllable":"ㄍㄨㄥ","tone":1},{"literal":"A"},{"literal":"😀"}])");
    document.records[1].content.revice = true;
    document.records[2].action = "delete";
    const auto json = rfl::json::write(document);
    auto preview = fixture.writer->preview_training_data_import(json, password, tables_directory);
    require(preview.valid() && !preview.applied && preview.kept == 1 && preview.modified == 1 && preview.deleted == 1,
            "preview counts each explicit action");
    require(fixture.scalar("SELECT COUNT(*) FROM training_commits") == 4, "preview does not delete");
    require(fixture.field("modify", "context", false) == unmodified_ciphertext, "preview does not modify");
    auto result = fixture.apply(document);
    require(result.valid() && result.applied && result.modified == 1 && result.deleted == 1, "batch applied");
    require(fixture.scalar("SELECT COUNT(*) FROM training_commits") == 3, "omitted record remains");
    require(fixture.field("keep", "answer", false) == retained_ciphertext, "keep does not rewrite encryption");
    require(fixture.field("modify", "context", false) != unmodified_ciphertext, "modify writes encrypted data");
    require(fixture.field("modify", "answer") == "公A😀", "mixed Unicode modification persisted");
    require(fixture.field("modify", "reading") == "ㄍㄨㄥ  A 😀", "display reading rebuilt from padding");
    require(fixture.scalar("SELECT revice FROM training_commits WHERE event_id='modify'") == 1,
            "manual-selection flag updated");
    require(fixture.writer->pending_count() == 3, "available count refreshed after import");
    const auto config = fixture.path.parent_path() / "config.json";
    {
        std::ofstream output(config, std::ios::binary);
        output << R"({"vocab_size":32768,"max_position_embeddings":384})";
    }
    const auto dataset = write_lora_numeric_dataset(
        fixture.writer->pending_records({u"modify"}, password), tables_directory,
        config, fixture.path.parent_path() / "training.jsonl", 384);
    require(dataset.written == 1 && dataset.samples == 3 && dataset.skipped == 0,
            "validated modification is accepted by the real dataset builder");
    result = fixture.apply(document);
    require(result.valid() && result.already_applied == 2 && result.modified == 0 && result.deleted == 0,
            "identical import is idempotent");
    document.records[1].content.context += "再次修改";
    result = fixture.apply(document);
    require(!result.valid() && !result.applied, "consumed export cannot overwrite a later version");
    auto empty = fixture.document();
    empty.records.clear();
    require(fixture.apply(empty).valid() && fixture.scalar("SELECT COUNT(*) FROM training_commits") == 3,
            "empty records never imply deletion");
}

void file_export() {
    Fixture fixture;
    fixture.seed("pending");
    fixture.seed("trained");
    fixture.seed("excluded");
    fixture.train(u"trained");
    require(fixture.writer->exclude_unselected({}, {u"excluded"}), "excluded fixture prepared");
    const auto destination = fixture.path.parent_path() / L"\u8a13\u7df4\u8cc7\u6599.json";
    const auto read = [&] {
        std::ifstream input(destination, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    };
    {
        std::ofstream output(destination, std::ios::binary);
        output << "existing file";
    }
    rejects([&] { fixture.writer->export_training_data_to_file("wrong", destination); },
            "wrong password blocks file export");
    require(read() == "existing file", "failed authentication preserves the destination");
    fixture.writer->export_training_data_to_file(password, destination);
    const auto json = read();
    const auto document = exchange::parse_document(json);
    require(document.records.size() == 3, "file export includes pending, trained and excluded records");
    require(std::ranges::all_of(document.records, [](const auto& record) {
        return record.action == "keep" && record.content.answer == "公園";
    }), "file contains the exchange format and UTF-8 content");
    const auto handle = CreateFileW(destination.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(handle != INVALID_HANDLE_VALUE, "destination locked against replacement");
    {
        const std::unique_ptr<void, decltype(&CloseHandle)> lock(handle, CloseHandle);
        rejects([&] { fixture.writer->export_training_data_to_file(password, destination); },
                "replacement failure is reported");
    }
    require(read() == json, "failed replacement preserves the complete existing file");
    rejects([&] {
        fixture.writer->export_training_data_to_file(password, destination.parent_path() / "missing" / "data.json");
    }, "invalid destination fails cleanly");
    for (const auto& entry : std::filesystem::directory_iterator(destination.parent_path())) {
        require(entry.path().extension() != ".tmp", "file export leaves no plaintext temporary file");
    }
    require(fixture.writer->import_training_data(json, password, tables_directory).kept == 3,
            "saved export retains its database snapshot identity");
}

void malformed_json() {
    Fixture fixture;
    fixture.seed("one");
    const auto original = rfl::json::write(fixture.document());
    const auto replace = [&](std::string_view from, std::string_view to) {
        auto value = original;
        const auto position = value.find(from);
        require(position != std::string::npos, "malformed fixture replacement found");
        value.replace(position, from.size(), to);
        return value;
    };
    const auto check = [&](std::string_view value) {
        rejects<std::invalid_argument>([&] {
            (void)fixture.writer->import_training_data(value, password, tables_directory);
        }, "malformed input rejected");
    };
    check(original + "{}");
    check(original.substr(0, original.size() - 1));
    check(replace("\"action\":\"keep\"", "\"action\":\"delete\",\"action\":\"keep\""));
    check(replace("\"event_id\":\"one\"", "\"event_id\":\"one\",\"event_id\":\"two\""));
    check(replace("\"action\":\"keep\"", "\"action\":\"remove\""));
    check(replace("\"action\":\"keep\",", ""));
    check(replace("\"revice\":false", "\"revice\":0"));
    check(replace("\"revice\":false", "\"revice\":null"));
    check(replace("\"tone\":1", "\"tone\":1.0"));
    check(replace("\"tone\":1", "\"tone\":true"));
    check(replace("\"tone\":1", "\"tone\":6"));
    check(replace("\"tone\":1", "\"tone\":18446744073709551615"));
    check(replace("\"tone\":1", "\"tone\":1,\"literal\":\"公\""));
    check(replace("\"tone\":1", "\"tone\":1,\"extra\":true"));
    check(replace("\"context\":", "\"extra\":true,\"context\":"));
    check(replace("\"context\":", "\"context\":null,\"unused\":"));
    check(replace("\"one\"", "\"one\\u0000\""));
    check(replace("\"one\"", "\"\\uD800\""));
    check(replace("\"one\"", "\"\xff\""));
    check(replace("\"format_version\":1", "\"format_version\":2"));
    check(replace("\"format_version\":1", "\"format_version\":1.0"));
    auto document = exchange::parse_document(original);
    document.records.push_back(document.records.front());
    check(rfl::json::write(document));
    check(std::string(exchange::maximum_document_bytes + 1, ' '));
    require(fixture.scalar("SELECT COUNT(*) FROM training_commits") == 1, "malformed documents never delete");
}

void semantic_validation_and_atomicity() {
    Fixture fixture;
    fixture.seed("delete-first");
    fixture.seed("invalid-modify");
    const auto original = fixture.document();
    const auto exercise = [&](const std::function<void(exchange::Content&)>& corrupt) {
        auto document = original;
        document.records[0].action = "delete";
        document.records[1].action = "modify";
        corrupt(document.records[1].content);
        const auto result = fixture.apply(document);
        require(!result.valid() && !result.applied && result.issues.size() == 1 &&
                    result.issues.front().code == TrainingDataImportIssueCode::invalid_modification,
                "invalid modification blocks the entire batch");
        require(fixture.scalar("SELECT COUNT(*) FROM training_commits") == 2, "earlier delete rolled back");
    };
    exercise([](auto& c) { c.answer.clear(); });
    exercise([](auto& c) { c.answer = "公"; });
    exercise([](auto& c) { c.answer = "錯園"; });
    exercise([](auto& c) { c.padding[0].syllable = "abc"; });
    exercise([](auto& c) { c.padding[0].syllable = "ㄅㄅㄅ"; });
    exercise([](auto& c) { c.padding = exchange::parse_padding(R"([{"literal":"公"},{"literal":"園"}])"); });
    exercise([](auto& c) {
        c.padding = exchange::parse_padding(R"([{"syllable":"ㄍㄨㄥ","tone":1},{"literal":"X"}])");
    });
    exercise([](auto& c) {
        c.padding = exchange::parse_padding(R"([{"syllable":"ㄍㄨㄥ","tone":1},{"rawReading":"ㄅ"}])");
    });
    for (const auto action : {"keep", "delete"}) {
        auto document = original;
        document.records[1].action = action;
        document.records[1].content.answer = "被偷偷改寫";
        const auto result = fixture.apply(document);
        require(!result.valid() && result.issues.front().code ==
                    TrainingDataImportIssueCode::content_changed_without_modify, "unmarked edits rejected");
    }
    auto document = original;
    document.records[0].action = "delete";
    document.records[1].action = "modify";
    document.records[1].content.context = "有效修改";
    fixture.execute(
        "CREATE TRIGGER fail_exchange BEFORE UPDATE OF context ON training_commits "
        "WHEN NEW.event_id='invalid-modify' BEGIN SELECT RAISE(ABORT,'test failure'); END");
    rejects([&] { (void)fixture.apply(document); }, "database failure propagated");
    require(fixture.scalar("SELECT COUNT(*) FROM training_commits") == 2, "SQL error rolls back earlier deletion");
    require(fixture.scalar("SELECT COUNT(*) FROM training_export_records WHERE applied_digest IS NOT NULL") == 0,
            "SQL failure rolls back replay markers");
    fixture.execute("DROP TRIGGER fail_exchange");
    require(fixture.apply(document).applied, "rolled-back batch can be retried");
}

void identity_and_version_conflicts() {
    Fixture fixture;
    fixture.seed("one");
    auto document = fixture.document();
    auto invalid = document;
    invalid.source_id = std::string(64, '0');
    rejects<std::invalid_argument>([&] { (void)fixture.apply(invalid); }, "wrong database rejected");
    invalid = document;
    invalid.export_id = std::string(64, '0');
    rejects<std::invalid_argument>([&] { (void)fixture.apply(invalid); }, "unknown export rejected");
    invalid = document;
    invalid.records[0].event_id = "other";
    invalid.records[0].action = "delete";
    require(!fixture.apply(invalid).valid(), "unknown record ID rejected");
    invalid = document;
    invalid.records[0].version = std::string(64, '0');
    require(!fixture.apply(invalid).valid(), "edited version rejected");
    rejects([&] { (void)fixture.writer->export_training_data("wrong"); }, "wrong export password rejected");
    rejects([&] {
        (void)fixture.writer->import_training_data(rfl::json::write(document), "wrong", tables_directory);
    }, "wrong import password rejected");
    rejects([&] { (void)fixture.document({u"one", u"one"}); }, "duplicate selection rejected");
    rejects([&] { (void)fixture.document({u"unknown"}); }, "unknown selection rejected");
    auto edit = fixture.document();
    edit.records[0].action = "modify";
    edit.records[0].content.context = "新版本";
    require(fixture.apply(edit).applied, "first version updated");
    document.records[0].action = "delete";
    auto result = fixture.apply(document);
    require(!result.valid() && result.issues.front().code == TrainingDataImportIssueCode::version_conflict,
            "stale deletion rejected");
    auto preview_doc = fixture.document();
    preview_doc.records[0].action = "delete";
    require(fixture.writer->preview_training_data_import(rfl::json::write(preview_doc), password,
                                                        tables_directory).valid(), "preview initially valid");
    edit = fixture.document();
    edit.records[0].action = "modify";
    edit.records[0].content.context = "預覽後又被修改";
    require(fixture.apply(edit).applied && !fixture.apply(preview_doc).valid(), "apply revalidates after preview");
    auto missing = fixture.document();
    require(fixture.writer->delete_pending(u"one"), "record independently deleted");
    missing.records[0].action = "modify";
    require(!fixture.apply(missing).valid(), "modify never resurrects a missing record");
    missing.records[0].action = "keep";
    require(fixture.apply(missing).already_missing == 1, "keep does not resurrect");
    missing.records[0].action = "delete";
    result = fixture.apply(missing);
    require(result.applied && result.already_missing == 1, "missing deletion is a safe no-op");
    require(fixture.apply(missing).already_applied == 1, "missing deletion replay recognized");
    fixture.writer->reset_conversation_data();
    fixture.writer->configure_password(password);
    rejects<std::invalid_argument>([&] { (void)fixture.apply(document); }, "reset invalidates old exports");
}

void history_and_training_coordination() {
    Fixture fixture;
    fixture.seed("trained");
    auto document = fixture.document();
    // A new training association after export must be discovered at apply time.
    const auto run = fixture.train(u"trained");
    const auto original_answer = fixture.field("trained", "answer", false);
    document.records[0].action = "modify";
    auto unchanged = fixture.apply(document);
    require(unchanged.applied && unchanged.kept == 1 && unchanged.modified == 0 &&
                unchanged.replacements.empty(), "no-op trained modification does not create a duplicate pending sample");
    document.records[0].content.context = "修正過的訓練前文";
    {
        auto lease = fixture.writer->acquire_training_lease();
        // The training worker can release a lease acquired on another thread.
        std::thread worker([lease = std::move(lease)] { (void)lease; });
        worker.join();
    }
    {
        auto lease = fixture.writer->acquire_training_lease();
        rejects([&] { (void)fixture.apply(document); }, "import blocked while training uses records");
        require(!fixture.writer->delete_pending(u"trained"), "single deletion also respects training lease");
        require(!fixture.writer->exclude_unselected({}, {u"trained"}), "exclusion respects training lease");
        rejects([&] { fixture.writer->reset_conversation_data(); }, "reset respects training lease");
    }
    fixture.execute(
        "CREATE TRIGGER fail_revision BEFORE INSERT ON training_commits "
        "WHEN NEW.event_id LIKE 'revision:%' BEGIN SELECT RAISE(ABORT,'test failure'); END");
    rejects([&] { (void)fixture.apply(document); }, "revision insertion failure propagated");
    require(fixture.scalar("SELECT COUNT(*) FROM training_commit_retirements") == 0 &&
                fixture.scalar("SELECT COUNT(*) FROM lora_run_commits") == 1 &&
                fixture.field("trained", "training_state", false) == "pending",
            "failed revision insertion rolls back historical retirement");
    fixture.execute("DROP TRIGGER fail_revision");
    auto result = fixture.apply(document);
    require(result.applied && result.modified == 1 && result.replacements.size() == 1, "trained edit creates revision");
    const auto replacement = result.replacements.front().replacement_event_id;
    require(fixture.field("trained", "answer", false) == original_answer, "historical ciphertext unchanged");
    require(fixture.field("trained", "training_state", false) == "excluded", "historical row retired");
    require(fixture.field(replacement, "revision_of", false) == "trained", "revision retains provenance");
    require(fixture.field(replacement, "context") == "修正過的訓練前文", "new revision encrypted under new identity");
    require(fixture.scalar("SELECT COUNT(*) FROM lora_run_commits") == 1, "history association preserved");
    require(fixture.writer->lora_training_run(run.id)->record_count == 1, "history counts preserved");
    require(fixture.writer->available_count(run.id) == 1, "new revision eligible on trained lineage");
    auto exported = fixture.document();
    require(exported.records.size() == 1 && exported.records.front().event_id == replacement,
            "retired original excluded from future exports");
    require(fixture.apply(document).replacements.front().replacement_event_id == replacement,
            "replay returns the same revision ID");
    fixture.train(utf8::utf8to16(replacement));
    exported = fixture.document();
    exported.records[0].action = "delete";
    require(fixture.apply(exported).applied, "trained revision deleted logically");
    require(fixture.scalar("SELECT COUNT(*) FROM lora_run_commits") == 2 && fixture.document().records.empty(),
            "trained deletion preserves history and removes live record");
    fixture.writer.reset();
    fixture.writer = std::make_unique<TrainingDataWriter>(fixture.path);
    require(fixture.document().records.empty(), "retirement survives restart");
}

void legacy_and_incomplete_records() {
    Fixture fixture;
    fixture.seed("raw", "公ㄅ", R"([{"syllable":"ㄍㄨㄥ","tone":1},{"rawReading":"ㄅ"}])");
    auto document = fixture.document();
    require(fixture.apply(document).kept == 1, "incomplete original may round-trip unchanged");
    document.records[0].action = "delete";
    require(fixture.apply(document).deleted == 1, "incomplete original may be explicitly deleted");
    fixture.seed("legacy");
    fixture.execute("INSERT INTO legacy_training_unknown SELECT id FROM training_commits WHERE event_id='legacy'");
    document = fixture.document();
    document.records[0].action = "modify";
    document.records[0].content.context = "舊版資料修正";
    const auto result = fixture.apply(document);
    require(result.applied && result.replacements.size() == 1, "unknown legacy training history is preserved");
    require(fixture.scalar("SELECT COUNT(*) FROM legacy_training_unknown") == 1, "legacy association retained");
}

void selection_and_state_changes() {
    Fixture fixture;
    fixture.seed("selected");
    fixture.seed("unselected");
    auto document = fixture.document({u"selected"});
    require(document.records.size() == 1 && document.records.front().event_id == "selected",
            "subset export includes only the requested IDs");
    fixture.seed("new-after-export");
    document.records[0].action = "delete";
    require(fixture.apply(document).deleted == 1 &&
                fixture.scalar("SELECT COUNT(*) FROM training_commits") == 2,
            "subset deletion leaves unselected and subsequently added records alone");
    document = fixture.document({u"unselected"});
    document.records[0].action = "modify";
    require(fixture.writer->exclude_unselected({}, {u"unselected"}), "record excluded after export");
    require(!fixture.apply(document).valid(), "training-state change invalidates the exported version");
    document = fixture.document({u"unselected"});
    document.records[0].action = "modify";
    document.records[0].content.context = "修改已排除的資料";
    require(fixture.apply(document).applied &&
                fixture.field("unselected", "training_state", false) == "excluded",
            "editing an untrained excluded record does not implicitly opt it into training");
}

}  // namespace

int main() {
    try {
        round_trip_and_explicit_actions();
        file_export();
        malformed_json();
        semantic_validation_and_atomicity();
        identity_and_version_conflicts();
        history_and_training_coordination();
        legacy_and_incomplete_records();
        selection_and_state_changes();
        std::cout << "training exchange tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
