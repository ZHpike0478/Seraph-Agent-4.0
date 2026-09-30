#include "hermes/session_store.hpp"

#include <sqlite3.h>

#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace hermes {
namespace {

void check_sqlite(sqlite3* database, int result, std::string_view operation) {
    if (result != SQLITE_OK) {
        throw std::runtime_error(
            std::string(operation) + ": " + sqlite3_errmsg(database));
    }
}

void check_step(sqlite3* database, int result, std::string_view operation) {
    if (result != SQLITE_DONE) {
        throw std::runtime_error(
            std::string(operation) + ": " + sqlite3_errmsg(database));
    }
}

class Statement {
public:
    Statement(sqlite3* database, const char* sql) : database_(database) {
        check_sqlite(database_, sqlite3_prepare_v2(database_, sql, -1, &value_, nullptr),
                     "prepare SQLite statement");
    }

    ~Statement() {
        sqlite3_finalize(value_);
    }

    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;

    sqlite3_stmt* get() const {
        return value_;
    }

private:
    sqlite3* database_;
    sqlite3_stmt* value_{nullptr};
};

void bind_text(sqlite3* database, sqlite3_stmt* statement, int index,
               std::string_view value) {
    if (value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw std::length_error("SQLite message field exceeds the supported size");
    }
    const int result = sqlite3_bind_text(
        statement, index, value.empty() ? "" : value.data(),
        static_cast<int>(value.size()), SQLITE_TRANSIENT);
    check_sqlite(database, result, "bind SQLite text");
}

} // namespace

SessionStore::SessionStore(const std::filesystem::path& path) {
    const std::string native_path = path.string();
    const int open_result = sqlite3_open_v2(
        native_path.c_str(), &database_,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (open_result != SQLITE_OK) {
        const std::string message =
            database_ == nullptr ? "unable to open SQLite database"
                                 : sqlite3_errmsg(database_);
        if (database_ != nullptr) {
            sqlite3_close(database_);
            database_ = nullptr;
        }
        throw std::runtime_error("open SQLite database: " + message);
    }

    sqlite3_busy_timeout(database_, 5000);
    char* error = nullptr;
    const int result = sqlite3_exec(
        database_,
        "CREATE TABLE IF NOT EXISTS messages ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "session_id TEXT NOT NULL,"
        "role TEXT NOT NULL CHECK(role IN ('system','user','assistant')),"
        "content TEXT NOT NULL,"
        "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP"
        ");"
        "CREATE INDEX IF NOT EXISTS messages_by_session "
        "ON messages(session_id, id);"
        "CREATE TABLE IF NOT EXISTS sessions ("
        "session_id TEXT PRIMARY KEY,"
        "model TEXT NOT NULL DEFAULT '',"
        "updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP"
        ");",
        nullptr, nullptr, &error);
    if (result != SQLITE_OK) {
        const std::string message = error == nullptr ? sqlite3_errmsg(database_) : error;
        sqlite3_free(error);
        sqlite3_close(database_);
        database_ = nullptr;
        throw std::runtime_error("initialize SQLite schema: " + message);
    }

    error = nullptr;
    const int migration_result = sqlite3_exec(
        database_,
        "INSERT OR IGNORE INTO sessions(session_id, model, updated_at) "
        "SELECT session_id, '', MAX(created_at) FROM messages GROUP BY session_id",
        nullptr, nullptr, &error);
    if (migration_result != SQLITE_OK) {
        const std::string message = error == nullptr ? sqlite3_errmsg(database_) : error;
        sqlite3_free(error);
        sqlite3_close(database_);
        database_ = nullptr;
        throw std::runtime_error("migrate SQLite sessions: " + message);
    }
}

SessionStore::~SessionStore() {
    if (database_ != nullptr) {
        sqlite3_close(database_);
    }
}

void SessionStore::append_message(std::string_view session_id, std::string_view role,
                                  std::string_view content) {
    if (session_id.empty()) {
        throw std::invalid_argument("session ID must not be empty");
    }
    if (role != "system" && role != "user" && role != "assistant") {
        throw std::invalid_argument("message role must be system, user, or assistant");
    }
    ensure_session(session_id, "");
    insert_message(session_id, role, content);
}

void SessionStore::append_turn(std::string_view session_id,
                               std::string_view user_content,
                               std::string_view assistant_content) {
    if (session_id.empty()) {
        throw std::invalid_argument("session ID must not be empty");
    }
    ensure_session(session_id, "");
    check_sqlite(database_, sqlite3_exec(database_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr),
                 "begin SQLite transaction");
    try {
        insert_message(session_id, "user", user_content);
        insert_message(session_id, "assistant", assistant_content);
        check_sqlite(database_,
                     sqlite3_exec(database_, "COMMIT", nullptr, nullptr, nullptr),
                     "commit SQLite transaction");
    } catch (...) {
        sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

void SessionStore::ensure_session(std::string_view session_id,
                                  std::string_view default_model) {
    if (session_id.empty()) {
        throw std::invalid_argument("session ID must not be empty");
    }
    Statement statement(
        database_,
        "INSERT INTO sessions(session_id, model) VALUES(?1, ?2) "
        "ON CONFLICT(session_id) DO UPDATE SET "
        "model = CASE WHEN sessions.model = '' "
        "THEN excluded.model ELSE sessions.model END");
    bind_text(database_, statement.get(), 1, session_id);
    bind_text(database_, statement.get(), 2, default_model);
    check_step(database_, sqlite3_step(statement.get()), "create SQLite session");
}

bool SessionStore::session_exists(std::string_view session_id) const {
    if (session_id.empty()) {
        return false;
    }
    Statement statement(database_, "SELECT 1 FROM sessions WHERE session_id = ?1");
    bind_text(database_, statement.get(), 1, session_id);
    const int result = sqlite3_step(statement.get());
    if (result == SQLITE_ROW) {
        return true;
    }
    if (result != SQLITE_DONE) {
        check_sqlite(database_, result, "check SQLite session");
    }
    return false;
}

std::string SessionStore::model_for(std::string_view session_id) const {
    if (session_id.empty()) {
        throw std::invalid_argument("session ID must not be empty");
    }
    Statement statement(database_, "SELECT model FROM sessions WHERE session_id = ?1");
    bind_text(database_, statement.get(), 1, session_id);
    const int result = sqlite3_step(statement.get());
    if (result == SQLITE_DONE) {
        throw std::runtime_error("session does not exist");
    }
    if (result != SQLITE_ROW) {
        check_sqlite(database_, result, "read SQLite session model");
    }
    const auto* model = sqlite3_column_text(statement.get(), 0);
    const int model_size = sqlite3_column_bytes(statement.get(), 0);
    return model == nullptr
               ? ""
               : std::string(reinterpret_cast<const char*>(model),
                             static_cast<std::size_t>(model_size));
}

void SessionStore::set_model(std::string_view session_id, std::string_view model) {
    if (session_id.empty()) {
        throw std::invalid_argument("session ID must not be empty");
    }
    if (model.empty()) {
        throw std::invalid_argument("model name must not be empty");
    }
    Statement statement(
        database_,
        "INSERT INTO sessions(session_id, model) VALUES(?1, ?2) "
        "ON CONFLICT(session_id) DO UPDATE SET "
        "model = excluded.model, updated_at = CURRENT_TIMESTAMP");
    bind_text(database_, statement.get(), 1, session_id);
    bind_text(database_, statement.get(), 2, model);
    check_step(database_, sqlite3_step(statement.get()), "set SQLite session model");
}

std::vector<SessionSummary> SessionStore::list_sessions() const {
    Statement statement(
        database_,
        "SELECT sessions.session_id, sessions.model, COUNT(messages.id) "
        "FROM sessions LEFT JOIN messages "
        "ON messages.session_id = sessions.session_id "
        "GROUP BY sessions.session_id "
        "ORDER BY sessions.updated_at DESC, sessions.session_id ASC");

    std::vector<SessionSummary> sessions;
    int result = sqlite3_step(statement.get());
    while (result == SQLITE_ROW) {
        const auto* session_id = sqlite3_column_text(statement.get(), 0);
        const auto* model = sqlite3_column_text(statement.get(), 1);
        sessions.push_back(SessionSummary{
            session_id == nullptr
                ? ""
                : reinterpret_cast<const char*>(session_id),
            model == nullptr ? "" : reinterpret_cast<const char*>(model),
            sqlite3_column_int(statement.get(), 2)});
        result = sqlite3_step(statement.get());
    }
    if (result != SQLITE_DONE) {
        check_sqlite(database_, result, "list SQLite sessions");
    }
    return sessions;
}

std::vector<ChatMessage> SessionStore::load(std::string_view session_id) const {
    if (session_id.empty()) {
        throw std::invalid_argument("session ID must not be empty");
    }
    Statement statement(
        database_,
        "SELECT role, content FROM messages WHERE session_id = ?1 ORDER BY id");
    bind_text(database_, statement.get(), 1, session_id);

    std::vector<ChatMessage> messages;
    int result = sqlite3_step(statement.get());
    while (result == SQLITE_ROW) {
        const auto* role = sqlite3_column_text(statement.get(), 0);
        const auto* content = sqlite3_column_text(statement.get(), 1);
        const int role_size = sqlite3_column_bytes(statement.get(), 0);
        const int content_size = sqlite3_column_bytes(statement.get(), 1);
        messages.push_back(ChatMessage{
            role == nullptr
                ? ""
                : std::string(reinterpret_cast<const char*>(role),
                              static_cast<std::size_t>(role_size)),
            content == nullptr
                ? ""
                : std::string(reinterpret_cast<const char*>(content),
                              static_cast<std::size_t>(content_size))});
        result = sqlite3_step(statement.get());
    }
    if (result != SQLITE_DONE) {
        check_sqlite(database_, result, "read SQLite session");
    }
    return messages;
}

void SessionStore::insert_message(std::string_view session_id, std::string_view role,
                                  std::string_view content) const {
    Statement statement(
        database_,
        "INSERT INTO messages(session_id, role, content) VALUES(?1, ?2, ?3)");
    bind_text(database_, statement.get(), 1, session_id);
    bind_text(database_, statement.get(), 2, role);
    bind_text(database_, statement.get(), 3, content);
    check_step(database_, sqlite3_step(statement.get()), "insert SQLite message");

    Statement update_session(
        database_,
        "UPDATE sessions SET updated_at = CURRENT_TIMESTAMP WHERE session_id = ?1");
    bind_text(database_, update_session.get(), 1, session_id);
    check_step(database_, sqlite3_step(update_session.get()), "update SQLite session");
}

void SessionStore::delete_sessions_with_prefix(std::string_view prefix) {
    if (prefix.empty()) {
        throw std::invalid_argument("session prefix must not be empty");
    }
    check_sqlite(database_,
                 sqlite3_exec(database_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr),
                 "begin session cleanup");
    try {
        for (const char* sql : {
                 "DELETE FROM messages WHERE substr(session_id, 1, length(?1)) = ?1",
                 "DELETE FROM sessions WHERE substr(session_id, 1, length(?1)) = ?1"}) {
            Statement statement(database_, sql);
            bind_text(database_, statement.get(), 1, prefix);
            check_step(database_, sqlite3_step(statement.get()), "delete account sessions");
        }
        check_sqlite(database_,
                     sqlite3_exec(database_, "COMMIT", nullptr, nullptr, nullptr),
                     "commit session cleanup");
    } catch (...) {
        sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

} // namespace hermes
