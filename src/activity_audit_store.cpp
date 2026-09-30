#include "hermes/activity_audit_store.hpp"

#include <sqlite3.h>

#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace hermes {
namespace {

void check_sqlite(sqlite3* database, int result, std::string_view operation) {
    if (result != SQLITE_OK) {
        throw std::runtime_error(std::string(operation) + ": " +
                                 sqlite3_errmsg(database));
    }
}

void check_step(sqlite3* database, int result, std::string_view operation) {
    if (result != SQLITE_DONE) {
        throw std::runtime_error(std::string(operation) + ": " +
                                 sqlite3_errmsg(database));
    }
}

class Statement {
public:
    Statement(sqlite3* database, const char* sql) : database_(database) {
        check_sqlite(database_,
                     sqlite3_prepare_v2(database_, sql, -1, &statement_, nullptr),
                     "prepare activity audit query");
    }

    ~Statement() {
        sqlite3_finalize(statement_);
    }

    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;

    sqlite3_stmt* get() const {
        return statement_;
    }

private:
    sqlite3* database_;
    sqlite3_stmt* statement_{nullptr};
};

void bind_text(sqlite3* database, sqlite3_stmt* statement, int index,
               std::string_view value) {
    if (value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw std::length_error("activity audit field exceeds the supported size");
    }
    check_sqlite(database,
                 sqlite3_bind_text(statement, index,
                                   value.empty() ? "" : value.data(),
                                   static_cast<int>(value.size()), SQLITE_TRANSIENT),
                 "bind activity audit field");
}

std::string column_string(sqlite3_stmt* statement, int index) {
    const auto* value = sqlite3_column_text(statement, index);
    const int size = sqlite3_column_bytes(statement, index);
    if (value == nullptr || size <= 0) {
        return {};
    }
    return std::string(reinterpret_cast<const char*>(value),
                       static_cast<std::size_t>(size));
}

ActivityAuditRecord read_record(sqlite3_stmt* statement) {
    ActivityAuditRecord record{};
    record.id = sqlite3_column_int64(statement, 0);
    record.occurred_at = sqlite3_column_int64(statement, 1);
    record.actor_account_id = sqlite3_column_int64(statement, 2);
    record.actor_email = column_string(statement, 3);
    record.method = column_string(statement, 4);
    record.path = column_string(statement, 5);
    record.status = sqlite3_column_int(statement, 6);
    record.client_ip = column_string(statement, 7);
    record.duration_ms = sqlite3_column_int64(statement, 8);
    return record;
}

} // namespace

ActivityAuditStore::ActivityAuditStore(const std::filesystem::path& path) {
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
        throw std::runtime_error("open activity audit database: " + message);
    }
    sqlite3_busy_timeout(database_, 5000);
    char* error = nullptr;
    const int schema_result = sqlite3_exec(
        database_,
        "CREATE TABLE IF NOT EXISTS activity_audit ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "occurred_at INTEGER NOT NULL DEFAULT (unixepoch()),"
        "actor_account_id INTEGER,"
        "actor_email TEXT NOT NULL DEFAULT '',"
        "method TEXT NOT NULL,"
        "path TEXT NOT NULL,"
        "status INTEGER NOT NULL,"
        "client_ip TEXT NOT NULL DEFAULT '',"
        "duration_ms INTEGER NOT NULL"
        ");"
        "CREATE INDEX IF NOT EXISTS activity_audit_by_time "
        "ON activity_audit(id DESC);",
        nullptr, nullptr, &error);
    if (schema_result != SQLITE_OK) {
        const std::string message =
            error == nullptr ? sqlite3_errmsg(database_) : error;
        sqlite3_free(error);
        sqlite3_close(database_);
        database_ = nullptr;
        throw std::runtime_error("initialize activity audit schema: " + message);
    }
}

ActivityAuditStore::~ActivityAuditStore() {
    if (database_ != nullptr) {
        sqlite3_close(database_);
    }
}

std::int64_t ActivityAuditStore::append(const ActivityAuditEvent& event) {
    if (event.actor_account_id < 0 || event.actor_email.size() > 254U ||
        event.method.empty() || event.method.size() > 16U ||
        event.path.empty() || event.path.size() > 2048U ||
        !event.path.starts_with("/v1/") || event.status < 100 ||
        event.status > 599 || event.client_ip.size() > 64U ||
        event.duration_ms < 0) {
        throw std::invalid_argument("invalid activity audit event");
    }
    Statement statement(
        database_,
        "INSERT INTO activity_audit("
        "actor_account_id, actor_email, method, path, status, client_ip, duration_ms"
        ") VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7)");
    if (event.actor_account_id == 0) {
        check_sqlite(database_, sqlite3_bind_null(statement.get(), 1),
                     "bind activity audit actor");
    } else {
        check_sqlite(database_,
                     sqlite3_bind_int64(statement.get(), 1, event.actor_account_id),
                     "bind activity audit actor");
    }
    bind_text(database_, statement.get(), 2, event.actor_email);
    bind_text(database_, statement.get(), 3, event.method);
    bind_text(database_, statement.get(), 4, event.path);
    check_sqlite(database_, sqlite3_bind_int(statement.get(), 5, event.status),
                 "bind activity audit status");
    bind_text(database_, statement.get(), 6, event.client_ip);
    check_sqlite(database_,
                 sqlite3_bind_int64(statement.get(), 7, event.duration_ms),
                 "bind activity audit duration");
    check_step(database_, sqlite3_step(statement.get()), "append activity audit event");
    return sqlite3_last_insert_rowid(database_);
}

ActivityAuditRecordPage ActivityAuditStore::list(
    std::size_t limit, std::int64_t before_id) const {
    if (limit == 0U || limit > 100U || before_id < 0) {
        throw std::invalid_argument(
            "audit limit must be 1..100 and cursor must not be negative");
    }
    Statement statement(
        database_,
        "SELECT id, occurred_at, COALESCE(actor_account_id, 0), actor_email, "
        "method, path, status, client_ip, duration_ms "
        "FROM activity_audit WHERE (?1=0 OR id<?1) "
        "ORDER BY id DESC LIMIT ?2");
    check_sqlite(database_, sqlite3_bind_int64(statement.get(), 1, before_id),
                 "bind activity audit cursor");
    check_sqlite(database_,
                 sqlite3_bind_int64(statement.get(), 2,
                                    static_cast<sqlite3_int64>(limit + 1U)),
                 "bind activity audit limit");
    ActivityAuditRecordPage page;
    page.next_cursor = 0;
    for (;;) {
        const int result = sqlite3_step(statement.get());
        if (result == SQLITE_DONE) {
            break;
        }
        if (result != SQLITE_ROW) {
            throw std::runtime_error("read activity audit records: " +
                                     std::string(sqlite3_errmsg(database_)));
        }
        page.events.push_back(read_record(statement.get()));
    }
    const bool has_more = page.events.size() > limit;
    if (has_more) {
        page.events.pop_back();
        page.next_cursor = page.events.back().id;
    }
    return page;
}

std::vector<ActivityAuditRecord> ActivityAuditStore::list_after(
    std::int64_t after_id, std::size_t limit) const {
    if (after_id < 0 || limit == 0U || limit > 100U) {
        throw std::invalid_argument(
            "audit cursor must not be negative and limit must be 1..100");
    }
    Statement statement(
        database_,
        "SELECT id, occurred_at, COALESCE(actor_account_id, 0), actor_email, "
        "method, path, status, client_ip, duration_ms "
        "FROM activity_audit WHERE id>?1 ORDER BY id ASC LIMIT ?2");
    check_sqlite(database_, sqlite3_bind_int64(statement.get(), 1, after_id),
                 "bind activity audit cursor");
    check_sqlite(database_,
                 sqlite3_bind_int64(statement.get(), 2,
                                    static_cast<sqlite3_int64>(limit)),
                 "bind activity audit limit");
    std::vector<ActivityAuditRecord> records;
    for (;;) {
        const int result = sqlite3_step(statement.get());
        if (result == SQLITE_DONE) {
            return records;
        }
        if (result != SQLITE_ROW) {
            throw std::runtime_error("read activity audit records: " +
                                     std::string(sqlite3_errmsg(database_)));
        }
        records.push_back(read_record(statement.get()));
    }
}

std::int64_t ActivityAuditStore::latest_id() const {
    Statement statement(database_, "SELECT COALESCE(MAX(id), 0) FROM activity_audit");
    const int result = sqlite3_step(statement.get());
    if (result != SQLITE_ROW) {
        throw std::runtime_error("read latest activity audit ID: " +
                                 std::string(sqlite3_errmsg(database_)));
    }
    return sqlite3_column_int64(statement.get(), 0);
}

} // namespace hermes
