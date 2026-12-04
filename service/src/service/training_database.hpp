#pragma once

#include "commit_crypto.hpp"

#include <sqlite3.h>
#include <utf8/cpp20.h>

#include <filesystem>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace llavon::service::training_database {

[[noreturn]] inline void throw_sqlite(sqlite3* database, std::string_view operation) {
    std::string message(operation);
    message += ": ";
    message += database ? sqlite3_errmsg(database) : "unable to open database";
    throw std::runtime_error(message);
}

class Database final {
public:
    explicit Database(const std::filesystem::path& path) {
        const std::string path_utf8 = utf8::utf16to8(path.u16string());
        if (sqlite3_open_v2(path_utf8.c_str(), &handle_,
                            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                                SQLITE_OPEN_FULLMUTEX,
                            nullptr) != SQLITE_OK) {
            const std::string message = handle_ ? sqlite3_errmsg(handle_)
                                                : "unable to open database";
            if (handle_) sqlite3_close(handle_);
            handle_ = nullptr;
            throw std::runtime_error(message);
        }
        try {
            if (sqlite3_busy_timeout(handle_, 3000) != SQLITE_OK) {
                throw_sqlite(handle_, "configure busy timeout");
            }
            execute("PRAGMA foreign_keys=ON");
            execute("PRAGMA synchronous=NORMAL");
        } catch (...) {
            sqlite3_close(handle_);
            handle_ = nullptr;
            throw;
        }
    }

    ~Database() {
        if (handle_) sqlite3_close(handle_);
    }

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    sqlite3* get() const noexcept { return handle_; }

    void execute(const char* sql) const {
        char* error = nullptr;
        if (sqlite3_exec(handle_, sql, nullptr, nullptr, &error) != SQLITE_OK) {
            std::string message = error ? error : sqlite3_errmsg(handle_);
            sqlite3_free(error);
            throw std::runtime_error(message);
        }
    }

private:
    sqlite3* handle_ = nullptr;
};

class Statement final {
public:
    Statement(sqlite3* database, const char* sql) : database_(database) {
        if (sqlite3_prepare_v2(database, sql, -1, &statement_, nullptr) != SQLITE_OK) {
            throw_sqlite(database, "prepare statement");
        }
    }

    ~Statement() {
        if (statement_) sqlite3_finalize(statement_);
    }

    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;

    sqlite3_stmt* get() const noexcept { return statement_; }

    void bind_text(int index, std::string_view value) {
        if (value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            throw std::length_error("database text exceeds SQLite binding limit");
        }
        if (sqlite3_bind_text(statement_, index, value.empty() ? "" : value.data(),
                              static_cast<int>(value.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
            throw_sqlite(database_, "bind text");
        }
    }

    void bind_integer(int index, sqlite3_int64 value) {
        if (sqlite3_bind_int64(statement_, index, value) != SQLITE_OK) {
            throw_sqlite(database_, "bind integer");
        }
    }

    void bind_real(int index, double value) {
        if (sqlite3_bind_double(statement_, index, value) != SQLITE_OK) {
            throw_sqlite(database_, "bind real");
        }
    }

    void bind_null(int index) {
        if (sqlite3_bind_null(statement_, index) != SQLITE_OK) {
            throw_sqlite(database_, "bind null");
        }
    }

    void execute() {
        if (sqlite3_step(statement_) != SQLITE_DONE) {
            throw_sqlite(database_, "execute statement");
        }
    }

    bool next() {
        const int result = sqlite3_step(statement_);
        if (result == SQLITE_ROW) return true;
        if (result == SQLITE_DONE) return false;
        throw_sqlite(database_, "read row");
    }

    void reset() {
        if (sqlite3_reset(statement_) != SQLITE_OK ||
            sqlite3_clear_bindings(statement_) != SQLITE_OK) {
            throw_sqlite(database_, "reset statement");
        }
    }

private:
    sqlite3* database_ = nullptr;
    sqlite3_stmt* statement_ = nullptr;
};

inline std::string column_text(sqlite3_stmt* statement, int column) {
    const auto* value = sqlite3_column_text(statement, column);
    if (!value) return {};
    return std::string(reinterpret_cast<const char*>(value),
                       static_cast<std::size_t>(sqlite3_column_bytes(statement, column)));
}

inline commit_crypto::PublicParameters read_parameters(Database& database) {
    Statement select(database.get(), "SELECT version,salt,public_key FROM commit_protection WHERE id=1");
    if (!select.next() || sqlite3_column_int(select.get(), 0) != 1) {
        throw std::runtime_error("commit password is not configured");
    }
    commit_crypto::PublicParameters parameters;
    commit_crypto::unhex(column_text(select.get(), 1), parameters.salt);
    commit_crypto::unhex(column_text(select.get(), 2), parameters.key);
    return parameters;
}

// Rolls back on validation failures and exceptions, including commit failures.
class Transaction final {
public:
    explicit Transaction(Database& database, bool write = true) : database_(database) {
        database_.execute(write ? "BEGIN IMMEDIATE" : "BEGIN");
    }
    ~Transaction() {
        if (!committed_) {
            try { database_.execute("ROLLBACK"); } catch (...) {}
        }
    }
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;
    void commit() {
        database_.execute("COMMIT");
        committed_ = true;
    }
private:
    Database& database_;
    bool committed_ = false;
};

}  // namespace llavon::service::training_database
