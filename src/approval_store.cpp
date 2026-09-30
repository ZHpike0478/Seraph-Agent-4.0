#include "hermes/approval_store.hpp"

#include <openssl/rand.h>
#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace hermes {
namespace {

constexpr std::int64_t kMaximumApprovalLifetimeSeconds = 3600;
constexpr std::size_t kMaximumArgumentsBytes = 1100000U;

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
                     "prepare approval query");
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
        throw std::length_error("approval field exceeds the supported size");
    }
    const char* data = value.empty() ? "" : value.data();
    check_sqlite(database,
                 sqlite3_bind_text(statement, index, data,
                                   static_cast<int>(value.size()), SQLITE_TRANSIENT),
                 "bind approval field");
}

std::int64_t now_seconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string random_id() {
    unsigned char bytes[16]{};
    if (RAND_bytes(bytes, static_cast<int>(sizeof(bytes))) != 1) {
        throw std::runtime_error("generate approval identifier");
    }
    constexpr char digits[] = "0123456789abcdef";
    std::string id;
    id.reserve(sizeof(bytes) * 2U);
    for (const unsigned char byte : bytes) {
        id.push_back(digits[byte >> 4U]);
        id.push_back(digits[byte & 0x0fU]);
    }
    return id;
}

std::string column_text(sqlite3_stmt* statement, int column) {
    const auto* value = sqlite3_column_text(statement, column);
    const int size = sqlite3_column_bytes(statement, column);
    return value == nullptr
               ? ""
               : std::string(reinterpret_cast<const char*>(value),
                             static_cast<std::size_t>(size));
}

void insert_event(sqlite3* database, std::string_view approval_id,
                  std::int64_t actor_id, std::string_view event) {
    Statement insert(
        database,
        "INSERT INTO approval_audit(approval_id, actor_account_id, event) "
        "VALUES(?1, ?2, ?3)");
    bind_text(database, insert.get(), 1, approval_id);
    check_sqlite(database, sqlite3_bind_int64(insert.get(), 2, actor_id),
                 "bind approval audit actor");
    bind_text(database, insert.get(), 3, event);
    check_step(database, sqlite3_step(insert.get()), "write approval audit event");
}

void begin_transaction(sqlite3* database) {
    check_sqlite(database,
                 sqlite3_exec(database, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr),
                 "begin approval transaction");
}

void rollback(sqlite3* database) {
    static_cast<void>(
        sqlite3_exec(database, "ROLLBACK", nullptr, nullptr, nullptr));
}

} // namespace

ApprovalStore::ApprovalStore(const std::filesystem::path& path) {
    const std::string native_path = path.string();
    const int result = sqlite3_open_v2(
        native_path.c_str(), &database_,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (result != SQLITE_OK) {
        const std::string message =
            database_ == nullptr ? "unable to open SQLite database"
                                 : sqlite3_errmsg(database_);
        if (database_ != nullptr) {
            sqlite3_close(database_);
            database_ = nullptr;
        }
        throw std::runtime_error("open approval database: " + message);
    }
    sqlite3_busy_timeout(database_, 5000);
    initialize_schema();
}

ApprovalStore::~ApprovalStore() {
    if (database_ != nullptr) {
        sqlite3_close(database_);
    }
}

void ApprovalStore::initialize_schema() {
    char* error = nullptr;
    const int result = sqlite3_exec(
        database_,
        "PRAGMA foreign_keys=ON;"
        "CREATE TABLE IF NOT EXISTS tool_approvals ("
        "id TEXT PRIMARY KEY,"
        "requester_id INTEGER NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,"
        "tool_name TEXT NOT NULL,"
        "arguments_json TEXT,"
        "status TEXT NOT NULL CHECK(status IN "
        "('pending','executing','rejected','expired','executed','failed')),"
        "expires_at INTEGER NOT NULL,"
        "created_at INTEGER NOT NULL"
        ");"
        "CREATE INDEX IF NOT EXISTS tool_approvals_by_requester "
        "ON tool_approvals(requester_id, status, created_at);"
        "CREATE TABLE IF NOT EXISTS approval_audit ("
        "sequence INTEGER PRIMARY KEY AUTOINCREMENT,"
        "approval_id TEXT NOT NULL,"
        "actor_account_id INTEGER NOT NULL,"
        "event TEXT NOT NULL,"
        "created_at INTEGER NOT NULL DEFAULT (unixepoch())"
        ");"
        "CREATE INDEX IF NOT EXISTS approval_audit_by_approval "
        "ON approval_audit(approval_id, sequence);",
        nullptr, nullptr, &error);
    if (result != SQLITE_OK) {
        const std::string message =
            error == nullptr ? sqlite3_errmsg(database_) : error;
        sqlite3_free(error);
        throw std::runtime_error("initialize approval store: " + message);
    }
}

PendingApproval ApprovalStore::create(
    std::int64_t requester_id, std::string_view tool_name,
    const nlohmann::json& arguments, std::int64_t lifetime_seconds) {
    if (requester_id <= 0 || tool_name.empty() || tool_name.size() > 64U ||
        !arguments.is_object() || lifetime_seconds < 0 ||
        lifetime_seconds > kMaximumApprovalLifetimeSeconds) {
        throw std::invalid_argument("approval request is invalid");
    }
    const std::string encoded_arguments = arguments.dump();
    if (encoded_arguments.size() > kMaximumArgumentsBytes) {
        throw std::invalid_argument("approval arguments exceed the size limit");
    }
    const std::string id = random_id();
    const std::int64_t created_at = now_seconds();
    const std::int64_t expires_at = created_at + lifetime_seconds;
    std::lock_guard lock(mutex_);
    begin_transaction(database_);
    try {
        Statement insert(
            database_,
            "INSERT INTO tool_approvals"
            "(id, requester_id, tool_name, arguments_json, status, expires_at, created_at) "
            "VALUES(?1, ?2, ?3, ?4, 'pending', ?5, ?6)");
        bind_text(database_, insert.get(), 1, id);
        check_sqlite(database_, sqlite3_bind_int64(insert.get(), 2, requester_id),
                     "bind approval requester");
        bind_text(database_, insert.get(), 3, tool_name);
        bind_text(database_, insert.get(), 4, encoded_arguments);
        check_sqlite(database_, sqlite3_bind_int64(insert.get(), 5, expires_at),
                     "bind approval expiry");
        check_sqlite(database_, sqlite3_bind_int64(insert.get(), 6, created_at),
                     "bind approval creation time");
        check_step(database_, sqlite3_step(insert.get()), "create approval");
        insert_event(database_, id, requester_id, "requested");
        check_sqlite(database_,
                     sqlite3_exec(database_, "COMMIT", nullptr, nullptr, nullptr),
                     "commit approval request");
    } catch (...) {
        rollback(database_);
        throw;
    }
    return PendingApproval{id, std::string(tool_name), "pending", expires_at,
                           arguments};
}

std::vector<PendingApproval> ApprovalStore::list_pending(
    std::int64_t requester_id) const {
    if (requester_id <= 0) {
        throw std::invalid_argument("requester ID must be positive");
    }
    std::lock_guard lock(mutex_);
    begin_transaction(database_);
    try {
        Statement expired(
            database_,
            "SELECT id, requester_id FROM tool_approvals "
            "WHERE status = 'pending' AND expires_at <= ?1");
        check_sqlite(database_, sqlite3_bind_int64(expired.get(), 1, now_seconds()),
                     "bind approval expiration time");
        std::vector<std::pair<std::string, std::int64_t>> expired_approvals;
        for (;;) {
            const int result = sqlite3_step(expired.get());
            if (result == SQLITE_DONE) {
                break;
            }
            if (result != SQLITE_ROW) {
                throw std::runtime_error(
                    "find expired approvals: " +
                    std::string(sqlite3_errmsg(database_)));
            }
            expired_approvals.emplace_back(
                column_text(expired.get(), 0),
                sqlite3_column_int64(expired.get(), 1));
        }
        for (const auto& [id, owner_id] : expired_approvals) {
            Statement expire(
                database_,
                "UPDATE tool_approvals SET status = 'expired', arguments_json = NULL "
                "WHERE id = ?1 AND status = 'pending'");
            bind_text(database_, expire.get(), 1, id);
            check_step(database_, sqlite3_step(expire.get()), "expire approval");
            if (sqlite3_changes(database_) == 1) {
                insert_event(database_, id, owner_id, "expired");
            }
        }
        check_sqlite(database_,
                     sqlite3_exec(database_, "COMMIT", nullptr, nullptr, nullptr),
                     "commit approval expiration sweep");
    } catch (...) {
        rollback(database_);
        throw;
    }
    Statement query(
        database_,
        "SELECT id, tool_name, status, expires_at, arguments_json "
        "FROM tool_approvals "
        "WHERE requester_id = ?1 AND status = 'pending' AND expires_at > ?2 "
        "ORDER BY created_at DESC LIMIT 50");
    check_sqlite(database_, sqlite3_bind_int64(query.get(), 1, requester_id),
                 "bind approval requester");
    check_sqlite(database_, sqlite3_bind_int64(query.get(), 2, now_seconds()),
                 "bind current time");
    std::vector<PendingApproval> approvals;
    for (;;) {
        const int result = sqlite3_step(query.get());
        if (result == SQLITE_DONE) {
            return approvals;
        }
        if (result != SQLITE_ROW) {
            throw std::runtime_error("list pending approvals: " +
                                     std::string(sqlite3_errmsg(database_)));
        }
        nlohmann::json arguments;
        try {
            arguments = nlohmann::json::parse(column_text(query.get(), 4));
        } catch (const nlohmann::json::exception&) {
            throw std::runtime_error("stored approval arguments are invalid");
        }
        approvals.push_back(PendingApproval{
            column_text(query.get(), 0), column_text(query.get(), 1),
            column_text(query.get(), 2), sqlite3_column_int64(query.get(), 3),
            std::move(arguments)});
    }
}

ApprovalClaim ApprovalStore::begin_decision(
    std::string_view approval_id, std::int64_t requester_id, bool approve) {
    if (approval_id.size() != 32U || requester_id <= 0) {
        throw std::invalid_argument("approval not found");
    }
    std::lock_guard lock(mutex_);
    begin_transaction(database_);
    try {
        Statement query(
            database_,
            "SELECT tool_name, arguments_json, status, expires_at "
            "FROM tool_approvals WHERE id = ?1 AND requester_id = ?2");
        bind_text(database_, query.get(), 1, approval_id);
        check_sqlite(database_, sqlite3_bind_int64(query.get(), 2, requester_id),
                     "bind approval requester");
        const int result = sqlite3_step(query.get());
        if (result == SQLITE_DONE) {
            throw std::invalid_argument("approval not found");
        }
        if (result != SQLITE_ROW) {
            throw std::runtime_error("read approval: " +
                                     std::string(sqlite3_errmsg(database_)));
        }
        const std::string tool_name = column_text(query.get(), 0);
        const std::string encoded_arguments = column_text(query.get(), 1);
        const std::string status = column_text(query.get(), 2);
        const std::int64_t expires_at = sqlite3_column_int64(query.get(), 3);
        if (status == "expired") {
            throw std::invalid_argument("approval expired");
        }
        if (status != "pending") {
            throw std::invalid_argument("approval is not pending");
        }
        if (expires_at <= now_seconds()) {
            Statement expire(
                database_,
                "UPDATE tool_approvals SET status = 'expired', arguments_json = NULL "
                "WHERE id = ?1 AND requester_id = ?2 AND status = 'pending'");
            bind_text(database_, expire.get(), 1, approval_id);
            check_sqlite(database_, sqlite3_bind_int64(expire.get(), 2, requester_id),
                         "bind approval requester");
            check_step(database_, sqlite3_step(expire.get()), "expire approval");
            insert_event(database_, approval_id, requester_id, "expired");
            check_sqlite(database_,
                         sqlite3_exec(database_, "COMMIT", nullptr, nullptr, nullptr),
                         "commit approval expiration");
            throw std::invalid_argument("approval expired");
        }
        const std::string new_status = approve ? "executing" : "rejected";
        Statement update(
            database_,
            "UPDATE tool_approvals SET status = ?1, "
            "arguments_json = CASE WHEN ?2 = 1 THEN arguments_json ELSE NULL END "
            "WHERE id = ?3 AND requester_id = ?4 AND status = 'pending'");
        bind_text(database_, update.get(), 1, new_status);
        check_sqlite(database_, sqlite3_bind_int(update.get(), 2, approve ? 1 : 0),
                     "bind approval decision");
        bind_text(database_, update.get(), 3, approval_id);
        check_sqlite(database_, sqlite3_bind_int64(update.get(), 4, requester_id),
                     "bind approval requester");
        check_step(database_, sqlite3_step(update.get()), "claim approval decision");
        if (sqlite3_changes(database_) != 1) {
            throw std::invalid_argument("approval is not pending");
        }
        insert_event(database_, approval_id, requester_id,
                     approve ? "approved" : "rejected");
        check_sqlite(database_,
                     sqlite3_exec(database_, "COMMIT", nullptr, nullptr, nullptr),
                     "commit approval decision");
        if (!approve) {
            return ApprovalClaim{std::string(approval_id), tool_name, "rejected",
                                 nullptr};
        }
        try {
            return ApprovalClaim{
                std::string(approval_id), tool_name, "executing",
                nlohmann::json::parse(encoded_arguments)};
        } catch (const nlohmann::json::exception&) {
            throw std::runtime_error("stored approval arguments are invalid");
        }
    } catch (const std::invalid_argument&) {
        rollback(database_);
        throw;
    } catch (...) {
        rollback(database_);
        throw;
    }
}

void ApprovalStore::finish(std::string_view approval_id,
                           std::int64_t requester_id, std::string_view status) {
    if (status != "executed" && status != "failed") {
        throw std::invalid_argument("approval terminal status is invalid");
    }
    std::lock_guard lock(mutex_);
    begin_transaction(database_);
    try {
        Statement update(
            database_,
            "UPDATE tool_approvals SET status = ?1, arguments_json = NULL "
            "WHERE id = ?2 AND requester_id = ?3 AND status = 'executing'");
        bind_text(database_, update.get(), 1, status);
        bind_text(database_, update.get(), 2, approval_id);
        check_sqlite(database_, sqlite3_bind_int64(update.get(), 3, requester_id),
                     "bind approval requester");
        check_step(database_, sqlite3_step(update.get()), "finish approval execution");
        if (sqlite3_changes(database_) != 1) {
            throw std::invalid_argument("approval is not executing");
        }
        insert_event(database_, approval_id, requester_id, status);
        check_sqlite(database_,
                     sqlite3_exec(database_, "COMMIT", nullptr, nullptr, nullptr),
                     "commit approval execution");
    } catch (...) {
        rollback(database_);
        throw;
    }
}

std::vector<std::string> ApprovalStore::audit_events(
    std::string_view approval_id, std::int64_t requester_id) const {
    if (requester_id <= 0) {
        throw std::invalid_argument("requester ID must be positive");
    }
    std::lock_guard lock(mutex_);
    Statement query(
        database_,
        "SELECT audit.event FROM approval_audit AS audit "
        "JOIN tool_approvals AS approval ON approval.id = audit.approval_id "
        "WHERE approval.id = ?1 AND approval.requester_id = ?2 "
        "ORDER BY audit.sequence");
    bind_text(database_, query.get(), 1, approval_id);
    check_sqlite(database_, sqlite3_bind_int64(query.get(), 2, requester_id),
                 "bind approval requester");
    std::vector<std::string> events;
    for (;;) {
        const int result = sqlite3_step(query.get());
        if (result == SQLITE_DONE) {
            return events;
        }
        if (result != SQLITE_ROW) {
            throw std::runtime_error("read approval audit: " +
                                     std::string(sqlite3_errmsg(database_)));
        }
        events.push_back(column_text(query.get(), 0));
    }
}

} // namespace hermes
