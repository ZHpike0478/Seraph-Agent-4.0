#include "hermes/settings_store.hpp"

#include <sqlite3.h>

#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace hermes {
namespace {

constexpr std::size_t kMaxSettingBytes = 65536U;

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

void check_row(sqlite3* database, int result, std::string_view operation) {
    if (result != SQLITE_ROW) {
        throw std::runtime_error(std::string(operation) + ": " +
                                 sqlite3_errmsg(database));
    }
}

class Statement {
public:
    Statement(sqlite3* database, const char* sql) : database_(database) {
        check_sqlite(database_,
                     sqlite3_prepare_v2(database_, sql, -1, &statement_, nullptr),
                     "prepare settings query");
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
        throw std::length_error("setting field exceeds the supported size");
    }
    check_sqlite(database,
                 sqlite3_bind_text(statement, index,
                                   value.empty() ? "" : value.data(),
                                   static_cast<int>(value.size()), SQLITE_TRANSIENT),
                 "bind settings field");
}

std::string column_string(sqlite3_stmt* statement, int index) {
    const auto* text = sqlite3_column_text(statement, index);
    const int size = sqlite3_column_bytes(statement, index);
    if (text == nullptr || size <= 0) {
        return {};
    }
    return std::string(reinterpret_cast<const char*>(text),
                       static_cast<std::size_t>(size));
}

SettingRecord read_record(sqlite3_stmt* statement) {
    return SettingRecord{sqlite3_column_int64(statement, 0),
                         nlohmann::json::parse(column_string(statement, 1))};
}

void bind_record_data(sqlite3* database, sqlite3_stmt* statement, int index,
                     const nlohmann::json& data) {
    const std::string serialized = data.dump();
    bind_text(database, statement, index, serialized);
}

} // namespace

SettingsStore::SettingsStore(const std::filesystem::path& path) {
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
        throw std::runtime_error("open settings database: " + message);
    }
    sqlite3_busy_timeout(database_, 5000);
    check_sqlite(database_,
                 sqlite3_exec(database_, "PRAGMA foreign_keys=ON", nullptr, nullptr,
                              nullptr),
                 "enable settings foreign keys");
    char* error = nullptr;
    const int schema_result = sqlite3_exec(
        database_,
        "CREATE TABLE IF NOT EXISTS user_settings ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "account_id INTEGER NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,"
        "category TEXT NOT NULL CHECK(category IN "
        "('mcp','webhooks','skills','automations','tools','providers')),"
        "data TEXT NOT NULL,"
        "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
        "updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP"
        ");"
        "CREATE INDEX IF NOT EXISTS user_settings_by_owner "
        "ON user_settings(account_id, category, id);"
        "CREATE TABLE IF NOT EXISTS user_preferences ("
        "account_id INTEGER NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,"
        "preference TEXT NOT NULL CHECK(preference='theme'),"
        "value TEXT NOT NULL CHECK(value IN ('light','dark','system')),"
        "PRIMARY KEY(account_id, preference)"
        ");",
        nullptr, nullptr, &error);
    if (schema_result != SQLITE_OK) {
        const std::string message =
            error == nullptr ? sqlite3_errmsg(database_) : error;
        sqlite3_free(error);
        sqlite3_close(database_);
        database_ = nullptr;
        throw std::runtime_error("initialize settings schema: " + message);
    }
}

SettingsStore::~SettingsStore() {
    if (database_ != nullptr) {
        sqlite3_close(database_);
    }
}

std::vector<SettingRecord> SettingsStore::list(
    std::int64_t account_id, std::string_view category) const {
    validate_account_id(account_id);
    validate_category(category);
    Statement statement(
        database_,
        "SELECT id, data FROM user_settings "
        "WHERE account_id=?1 AND category=?2 ORDER BY id");
    check_sqlite(database_, sqlite3_bind_int64(statement.get(), 1, account_id),
                 "bind settings owner");
    bind_text(database_, statement.get(), 2, category);
    std::vector<SettingRecord> records;
    for (;;) {
        const int result = sqlite3_step(statement.get());
        if (result == SQLITE_DONE) {
            return records;
        }
        check_row(database_, result, "read settings");
        records.push_back(read_record(statement.get()));
    }
}

SettingRecord SettingsStore::create(std::int64_t account_id,
                                    std::string_view category,
                                    const nlohmann::json& data) {
    validate_account_id(account_id);
    validate_category(category);
    validate_record(data);
    Statement statement(
        database_,
        "INSERT INTO user_settings(account_id, category, data) "
        "VALUES(?1, ?2, ?3)");
    check_sqlite(database_, sqlite3_bind_int64(statement.get(), 1, account_id),
                 "bind settings owner");
    bind_text(database_, statement.get(), 2, category);
    bind_record_data(database_, statement.get(), 3, data);
    check_step(database_, sqlite3_step(statement.get()), "create settings record");
    return SettingRecord{sqlite3_last_insert_rowid(database_), data};
}

bool SettingsStore::update(std::int64_t account_id, std::string_view category,
                           std::int64_t setting_id,
                           const nlohmann::json& data) {
    validate_account_id(account_id);
    validate_category(category);
    validate_record(data);
    if (setting_id <= 0) {
        throw std::invalid_argument("setting ID must be a positive integer");
    }
    Statement statement(
        database_,
        "UPDATE user_settings SET data=?1, updated_at=CURRENT_TIMESTAMP "
        "WHERE id=?2 AND account_id=?3 AND category=?4");
    bind_record_data(database_, statement.get(), 1, data);
    check_sqlite(database_, sqlite3_bind_int64(statement.get(), 2, setting_id),
                 "bind setting ID");
    check_sqlite(database_, sqlite3_bind_int64(statement.get(), 3, account_id),
                 "bind settings owner");
    bind_text(database_, statement.get(), 4, category);
    check_step(database_, sqlite3_step(statement.get()), "update settings record");
    return sqlite3_changes(database_) == 1;
}

bool SettingsStore::erase(std::int64_t account_id, std::string_view category,
                          std::int64_t setting_id) {
    validate_account_id(account_id);
    validate_category(category);
    if (setting_id <= 0) {
        throw std::invalid_argument("setting ID must be a positive integer");
    }
    Statement statement(
        database_,
        "DELETE FROM user_settings "
        "WHERE id=?1 AND account_id=?2 AND category=?3");
    check_sqlite(database_, sqlite3_bind_int64(statement.get(), 1, setting_id),
                 "bind setting ID");
    check_sqlite(database_, sqlite3_bind_int64(statement.get(), 2, account_id),
                 "bind settings owner");
    bind_text(database_, statement.get(), 3, category);
    check_step(database_, sqlite3_step(statement.get()), "delete settings record");
    return sqlite3_changes(database_) == 1;
}

std::string SettingsStore::theme(std::int64_t account_id) const {
    validate_account_id(account_id);
    Statement statement(
        database_,
        "SELECT value FROM user_preferences "
        "WHERE account_id=?1 AND preference='theme'");
    check_sqlite(database_, sqlite3_bind_int64(statement.get(), 1, account_id),
                 "bind settings owner");
    const int result = sqlite3_step(statement.get());
    if (result == SQLITE_DONE) {
        return "system";
    }
    check_row(database_, result, "read theme preference");
    return column_string(statement.get(), 0);
}

void SettingsStore::set_theme(std::int64_t account_id, std::string_view theme_value) {
    validate_account_id(account_id);
    if (theme_value != "light" && theme_value != "dark" &&
        theme_value != "system") {
        throw std::invalid_argument("theme must be light, dark, or system");
    }
    Statement statement(
        database_,
        "INSERT INTO user_preferences(account_id, preference, value) "
        "VALUES(?1, 'theme', ?2) "
        "ON CONFLICT(account_id, preference) DO UPDATE SET value=excluded.value");
    check_sqlite(database_, sqlite3_bind_int64(statement.get(), 1, account_id),
                 "bind settings owner");
    bind_text(database_, statement.get(), 2, theme_value);
    check_step(database_, sqlite3_step(statement.get()), "save theme preference");
}

void SettingsStore::validate_account_id(std::int64_t account_id) {
    if (account_id <= 0) {
        throw std::invalid_argument("account ID must be a positive integer");
    }
}

void SettingsStore::validate_category(std::string_view category) {
    if (category != "mcp" && category != "webhooks" && category != "skills" &&
        category != "automations" && category != "tools" &&
        category != "providers") {
        throw std::invalid_argument("unknown settings category");
    }
}

void SettingsStore::validate_record(const nlohmann::json& data) {
    if (!data.is_object()) {
        throw std::invalid_argument("setting configuration must be a JSON object");
    }
    if (data.dump().size() > kMaxSettingBytes) {
        throw std::invalid_argument("setting configuration exceeds the 64 KiB limit");
    }
}

} // namespace hermes
