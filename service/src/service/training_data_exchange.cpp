#include "training_data_writer.hpp"
#include "training_data_access.hpp"
#include "training_data_exchange_codec.hpp"
#include "training_data_exchange_internal.hpp"

#include <ime-core/encoding_tables.hpp>
#include <rfl/json.hpp>
#include <utf8/cpp20.h>
#include <windows.h>

#include <memory>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace llavon::service {

struct TrainingDataLease::Impl {
    std::shared_ptr<TrainingDataActivity> activity;
    explicit Impl(std::shared_ptr<TrainingDataActivity> value) : activity(std::move(value)) {
        std::lock_guard lock(activity->mutex);
        ++activity->training_readers;
    }
    ~Impl() {
        std::lock_guard lock(activity->mutex);
        --activity->training_readers;
    }
};

TrainingDataLease::TrainingDataLease(std::shared_ptr<TrainingDataActivity> activity)
    : impl_(std::make_unique<Impl>(std::move(activity))) {}
TrainingDataLease::~TrainingDataLease() = default;
TrainingDataLease::TrainingDataLease(TrainingDataLease&&) noexcept = default;
TrainingDataLease& TrainingDataLease::operator=(TrainingDataLease&&) noexcept = default;

TrainingDataLease TrainingDataWriter::acquire_training_lease() const {
    return TrainingDataLease(training_activity_);
}

namespace training_exchange {
using namespace training_database;

void initialize_schema(Database& database) {
    database.execute(
        "CREATE TABLE IF NOT EXISTS training_exchange_identity("
        "id INTEGER PRIMARY KEY CHECK(id=1), source_id TEXT NOT NULL)");
    database.execute(
        "INSERT OR IGNORE INTO training_exchange_identity VALUES(1,lower(hex(randomblob(32))))");
    database.execute(
        "CREATE TABLE IF NOT EXISTS training_exports(export_id TEXT PRIMARY KEY,"
        "source_id TEXT NOT NULL) WITHOUT ROWID");
    database.execute(
        "CREATE TABLE IF NOT EXISTS training_export_records("
        "export_id TEXT NOT NULL REFERENCES training_exports(export_id) ON DELETE CASCADE,"
        "event_id TEXT NOT NULL, version TEXT NOT NULL, content_hash TEXT NOT NULL,"
        "applied_digest TEXT NULL, replacement_event_id TEXT NULL,"
        "PRIMARY KEY(export_id,event_id)) WITHOUT ROWID");
    database.execute(
        "CREATE TABLE IF NOT EXISTS training_commit_retirements("
        "commit_id INTEGER PRIMARY KEY REFERENCES training_commits(id) ON DELETE CASCADE)");
}

bool has_training_references(Database& database, std::int64_t id) {
    Statement query(database.get(),
        "SELECT EXISTS(SELECT 1 FROM lora_run_commits WHERE commit_id=?1) "
        "OR EXISTS(SELECT 1 FROM legacy_training_unknown WHERE commit_id=?1)");
    query.bind_integer(1, id);
    if (!query.next()) throw std::runtime_error("unable to inspect training references");
    return sqlite3_column_int(query.get(), 0) != 0;
}

void retire_or_delete(Database& database, std::int64_t id) {
    if (has_training_references(database, id)) {
        Statement retire(database.get(),
            "INSERT OR IGNORE INTO training_commit_retirements(commit_id) VALUES(?)");
        retire.bind_integer(1, id);
        retire.execute();
        Statement exclude(database.get(), "UPDATE training_commits SET training_state='excluded' WHERE id=?");
        exclude.bind_integer(1, id);
        exclude.execute();
    } else {
        Statement remove(database.get(), "DELETE FROM training_commits WHERE id=?");
        remove.bind_integer(1, id);
        remove.execute();
    }
}

namespace {

struct StoredRecord {
    std::int64_t id;
    std::string event_id;
    int schema_version;
    std::string context;
    std::string answer;
    std::string padding;
    std::string reading;
    bool revice;
    std::string event_type;
    std::string committed_at_utc;
    std::optional<std::string> revision_of;
    std::string training_state;
};

constexpr const char* select_rows =
    "SELECT id,event_id,schema_version,context,answer,padding_json,reading,revice,"
    "event_type,committed_at_utc,revision_of,training_state FROM training_commits ";
constexpr const char* live_rows =
    "NOT EXISTS(SELECT 1 FROM training_commit_retirements WHERE commit_id=training_commits.id) ";

StoredRecord stored_record(sqlite3_stmt* row) {
    return {.id = sqlite3_column_int64(row, 0), .event_id = column_text(row, 1),
            .schema_version = sqlite3_column_int(row, 2), .context = column_text(row, 3),
            .answer = column_text(row, 4), .padding = column_text(row, 5),
            .reading = column_text(row, 6), .revice = sqlite3_column_int(row, 7) != 0,
            .event_type = column_text(row, 8), .committed_at_utc = column_text(row, 9),
            .revision_of = sqlite3_column_type(row, 10) == SQLITE_NULL ? std::nullopt
                : std::optional(column_text(row, 10)), .training_state = column_text(row, 11)};
}

std::string source_id(Database& database) {
    Statement query(database.get(), "SELECT source_id FROM training_exchange_identity WHERE id=1");
    if (!query.next()) throw std::runtime_error("missing training exchange identity");
    return column_text(query.get(), 0);
}

Content decrypt(const StoredRecord& row, const commit_crypto::PublicParameters& parameters,
                const commit_crypto::PrivateKey& key) {
    if (row.schema_version != 2) throw std::runtime_error("unencrypted training record blocked");
    const auto open = [&](const std::string& value, const char* field) {
        return commit_crypto::open(value, row.event_id + "/" + field, parameters, key);
    };
    return {.context = open(row.context, "context"), .answer = open(row.answer, "answer"),
            .padding = parse_padding(open(row.padding, "padding_json")), .revice = row.revice};
}

struct Change {
    const Record* record;
    std::optional<StoredRecord> original;
    std::string request_digest;
    std::string replacement_event_id;
};

struct ImportPlan {
    TrainingDataImportResult result;
    std::vector<Change> changes;
};

ImportPlan plan_import(Database& database, const Document& document,
                       const ime::core::EncodingTables* tables, const commit_crypto::PrivateKey& key) {
    if (document.source_id != source_id(database)) throw std::invalid_argument("training exchange source mismatch");
    Statement exported(database.get(), "SELECT source_id FROM training_exports WHERE export_id=?");
    exported.bind_text(1, document.export_id);
    if (!exported.next() || column_text(exported.get(), 0) != document.source_id) {
        throw std::invalid_argument("unknown training export");
    }
    ImportPlan plan;
    Statement snapshot(database.get(),
        "SELECT version,content_hash,applied_digest,replacement_event_id FROM training_export_records "
        "WHERE export_id=? AND event_id=?");
    Statement current(database.get(), (std::string(select_rows) + "WHERE event_id=? AND " + live_rows).c_str());
    const auto issue = [&](const Record& record, TrainingDataImportIssueCode code, std::string message) {
        plan.result.issues.push_back({record.event_id, code, std::move(message)});
    };
    for (const auto& record : document.records) {
        snapshot.reset();
        snapshot.bind_text(1, document.export_id);
        snapshot.bind_text(2, record.event_id);
        if (!snapshot.next()) {
            issue(record, TrainingDataImportIssueCode::unknown_record, "record does not belong to this export");
            continue;
        }
        if (column_text(snapshot.get(), 0) != record.version) {
            issue(record, TrainingDataImportIssueCode::version_conflict, "exported version was changed");
            continue;
        }
        // Keyed fingerprints prevent dictionary attacks on short conversation
        // text by someone who can read the encrypted database/snapshot tables.
        const auto content_hash = digest(rfl::json::write(record.content), key.bytes);
        const auto request_digest = digest(rfl::json::write(record), key.bytes);
        const auto applied_digest = column_text(snapshot.get(), 2);
        if (!applied_digest.empty()) {
            if (applied_digest == request_digest) {
                ++plan.result.already_applied;
                const auto replacement = column_text(snapshot.get(), 3);
                if (!replacement.empty()) plan.result.replacements.push_back({record.event_id, replacement});
            } else {
                issue(record, TrainingDataImportIssueCode::already_consumed,
                      "record from this export was already applied with a different operation; export again");
            }
            continue;
        }
        if (record.action != "modify" && content_hash != column_text(snapshot.get(), 1)) {
            issue(record, TrainingDataImportIssueCode::content_changed_without_modify,
                  "keep/delete content must match the exported content");
            continue;
        }
        if (record.action == "modify") {
            const auto error = validate_modification(record.content, *tables);
            if (!error.empty()) {
                issue(record, TrainingDataImportIssueCode::invalid_modification, error);
                continue;
            }
        }
        current.reset();
        current.bind_text(1, record.event_id);
        if (!current.next()) {
            if (record.action == "modify") {
                issue(record, TrainingDataImportIssueCode::record_missing, "record no longer exists; it will not be recreated");
            } else {
                ++plan.result.already_missing;
                if (record.action == "delete") plan.changes.push_back({&record, std::nullopt, request_digest, {}});
            }
            continue;
        }
        auto original = stored_record(current.get());
        if (digest(rfl::json::write(original)) != record.version) {
            issue(record, TrainingDataImportIssueCode::version_conflict, "record changed since export");
            continue;
        }
        if (record.action == "keep" ||
            (record.action == "modify" && content_hash == column_text(snapshot.get(), 1))) {
            // A no-op modification must not create a fresh pending revision of
            // an already-trained sample or needlessly invalidate other exports.
            ++plan.result.kept;
            continue;
        }
        std::string replacement;
        if (record.action == "modify") {
            ++plan.result.modified;
            if (has_training_references(database, original.id)) {
                replacement = "revision:" + digest(document.export_id + "/" + request_digest);
                plan.result.replacements.push_back({record.event_id, replacement});
            }
        } else {
            ++plan.result.deleted;
        }
        plan.changes.push_back({&record, std::move(original), request_digest, std::move(replacement)});
    }
    return plan;
}

void write_modification(Database& database, const Change& change,
                        const commit_crypto::PublicParameters& parameters) {
    const auto& record = *change.record;
    const bool replace = !change.replacement_event_id.empty();
    const auto& event_id = replace ? change.replacement_event_id : record.event_id;
    Statement write(database.get(), replace
        ? "INSERT INTO training_commits(context,answer,padding_json,reading,revice,event_id,"
          "schema_version,event_type,committed_at_utc,revision_of,training_state) "
          "VALUES(?,?,?,?,?,?,2,'commit',?,?,'pending')"
        : "UPDATE training_commits SET context=?,answer=?,padding_json=?,reading=?,revice=? WHERE event_id=?");
    const auto seal = [&](int index, std::string_view plaintext, const char* field) {
        write.bind_text(index, commit_crypto::seal(plaintext, event_id + "/" + field, parameters));
    };
    seal(1, record.content.context, "context");
    seal(2, record.content.answer, "answer");
    seal(3, rfl::json::write(record.content.padding), "padding_json");
    seal(4, display_reading(record.content.padding), "reading");
    write.bind_integer(5, record.content.revice ? 1 : 0);
    write.bind_text(6, event_id);
    if (replace) {
        write.bind_text(7, change.original->committed_at_utc);
        write.bind_text(8, record.event_id);
        retire_or_delete(database, change.original->id);
    }
    write.execute();
}

TrainingDataImportResult process_import(Database& database, const Document& document,
                                        const commit_crypto::PublicParameters& parameters,
                                        const commit_crypto::PrivateKey& key,
                                        const ime::core::EncodingTables* tables, bool apply) {
    Transaction transaction(database, apply);
    auto plan = plan_import(database, document, tables, key);
    if (!apply || !plan.result.valid()) return plan.result;
    Statement applied(database.get(),
        "UPDATE training_export_records SET applied_digest=?,replacement_event_id=? "
        "WHERE export_id=? AND event_id=?");
    for (const auto& change : plan.changes) {
        if (change.original) {
            if (change.record->action == "delete") retire_or_delete(database, change.original->id);
            else write_modification(database, change, parameters);
        }
        applied.bind_text(1, change.request_digest);
        if (change.replacement_event_id.empty()) applied.bind_null(2);
        else applied.bind_text(2, change.replacement_event_id);
        applied.bind_text(3, document.export_id);
        applied.bind_text(4, change.record->event_id);
        applied.execute();
        applied.reset();
    }
    transaction.commit();
    plan.result.applied = true;
    return plan.result;
}

std::unique_ptr<ime::core::EncodingTables> modification_tables(
    const Document& document, const std::filesystem::path& directory) {
    for (const auto& record : document.records) {
        if (record.action == "modify") return std::make_unique<ime::core::EncodingTables>(directory);
    }
    return {};
}

}  // namespace
}  // namespace training_exchange

std::string TrainingDataWriter::export_training_data(
    std::string_view password, const std::vector<std::u16string>& event_ids) const {
    using namespace training_database;
    using namespace training_exchange;
    if (event_ids.size() > maximum_records) throw std::invalid_argument("too many export IDs");
    std::unordered_set<std::string> selected;
    for (const auto& id : event_ids) {
        const auto text = utf8::utf16to8(id);
        if (text.empty() || !selected.insert(text).second) throw std::invalid_argument("empty or duplicate export ID");
    }
    std::lock_guard protection_lock(protection_mutex_);
    Database database(database_path_);
    auto parameters = read_parameters(database);
    commit_crypto::PrivateKey key;
    commit_crypto::derive(password, parameters, key, true);
    Transaction transaction(database);
    Document document{.format_version = 1, .source_id = source_id(database), .export_id = random_id()};
    Statement add_export(database.get(), "INSERT INTO training_exports VALUES(?,?)");
    add_export.bind_text(1, document.export_id);
    add_export.bind_text(2, document.source_id);
    add_export.execute();
    Statement save(database.get(),
        "INSERT INTO training_export_records(export_id,event_id,version,content_hash) VALUES(?,?,?,?)");
    std::string selection_filter;
    if (!selected.empty()) {
        database.execute("CREATE TEMP TABLE export_selection(event_id TEXT PRIMARY KEY) WITHOUT ROWID");
        Statement select_id(database.get(), "INSERT INTO export_selection VALUES(?)");
        for (const auto& id : selected) {
            select_id.bind_text(1, id);
            select_id.execute();
            select_id.reset();
        }
        selection_filter = "AND event_id IN(SELECT event_id FROM export_selection) ";
    }
    const auto sql = std::string(select_rows) + "WHERE " + live_rows + selection_filter + "ORDER BY id";
    Statement query(database.get(), sql.c_str());
    std::size_t serialized_bytes = 0;
    while (query.next()) {
        const auto row = stored_record(query.get());
        if (document.records.size() >= maximum_records) throw std::length_error("too many records; export a subset");
        Record record{.event_id = row.event_id, .version = digest(rfl::json::write(row)),
                      .action = "keep", .content = decrypt(row, parameters, key)};
        const auto record_bytes = rfl::json::write(record).size();
        if (record_bytes > maximum_document_bytes - serialized_bytes) {
            throw std::length_error("export exceeds document limit; export a subset");
        }
        serialized_bytes += record_bytes;
        save.bind_text(1, document.export_id);
        save.bind_text(2, record.event_id);
        save.bind_text(3, record.version);
        save.bind_text(4, digest(rfl::json::write(record.content), key.bytes));
        save.execute();
        save.reset();
        document.records.push_back(std::move(record));
    }
    if (!selected.empty() && document.records.size() != selected.size()) {
        throw std::invalid_argument("an export ID does not exist or was retired");
    }
    auto json = rfl::json::write(document, rfl::json::pretty);
    // Ensure exports satisfy exactly the same size, Unicode and shape contract.
    (void)parse_document(json);
    transaction.commit();
    return json;
}

void TrainingDataWriter::export_training_data_to_file(
    std::string_view password, const std::filesystem::path& destination) const {
    struct ExportFile {
        std::filesystem::path temporary;
        std::string json;
        ~ExportFile() {
            if (!json.empty()) SecureZeroMemory(json.data(), json.size());
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
        }
    };
    auto temporary = destination;
    temporary += "." + training_exchange::random_id() + ".tmp";
    ExportFile file{std::move(temporary), export_training_data(password)};
    std::ofstream output;
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output.open(file.temporary, std::ios::binary | std::ios::trunc);
    output.write(file.json.data(), static_cast<std::streamsize>(file.json.size()));
    output.close();
    if (!MoveFileExW(file.temporary.c_str(), destination.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        throw std::system_error(static_cast<int>(GetLastError()),
                                std::system_category(), "save training data export");
    }
}

TrainingDataImportResult TrainingDataWriter::preview_training_data_import(
    std::string_view json, std::string_view password, const std::filesystem::path& tables_directory) const {
    using namespace training_database;
    using namespace training_exchange;
    const auto document = parse_document(json);
    const auto tables = modification_tables(document, tables_directory);
    std::lock_guard protection_lock(protection_mutex_);
    Database database(database_path_);
    auto parameters = read_parameters(database);
    commit_crypto::PrivateKey key;
    commit_crypto::derive(password, parameters, key, true);
    return process_import(database, document, parameters, key, tables.get(), false);
}

TrainingDataImportResult TrainingDataWriter::import_training_data(
    std::string_view json, std::string_view password, const std::filesystem::path& tables_directory) {
    using namespace training_database;
    using namespace training_exchange;
    const auto document = parse_document(json);
    const auto tables = modification_tables(document, tables_directory);
    TrainingDataImportResult result;
    {
        std::unique_lock activity_lock(training_activity_->mutex);
        if (training_activity_->training_readers != 0) throw std::runtime_error("training data is in use by training");
        std::lock_guard protection_lock(protection_mutex_);
        Database database(database_path_);
        database.execute("PRAGMA secure_delete=ON");
        auto parameters = read_parameters(database);
        commit_crypto::PrivateKey key;
        commit_crypto::derive(password, parameters, key, true);
        result = process_import(database, document, parameters, key, tables.get(), true);
    }
    if (result.applied) publish_latest_available_count();
    return result;
}

}  // namespace llavon::service
