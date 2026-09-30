#include "hermes/account_store.hpp"
#include "test_support.hpp"

#include <sqlite3.h>

#include <filesystem>
#include <chrono>
#include <atomic>
#include <random>
#include <stdexcept>
#include <string>

namespace {

class TemporaryDatabase {
public:
    TemporaryDatabase() {
        static std::atomic<std::uint64_t> sequence{0};
        std::random_device random;
        path_ = std::filesystem::temp_directory_path() /
                ("hermes-accounts-" + std::to_string(
                    std::chrono::steady_clock::now().time_since_epoch().count()) +
                 "-" + std::to_string(sequence.fetch_add(1)) + "-" +
                 std::to_string(random()) + ".db");
    }
    ~TemporaryDatabase() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
        std::filesystem::remove(path_.string() + "-journal", ignored);
        std::filesystem::remove(path_.string() + "-wal", ignored);
        std::filesystem::remove(path_.string() + "-shm", ignored);
    }
    const std::filesystem::path& path() const {
        return path_;
    }

private:
    std::filesystem::path path_;
};

} // namespace

HERMES_TEST(account_store_hashes_passwords_and_issues_revocable_tokens) {
    TemporaryDatabase database;
    hermes::AccountStore store(database.path());
    store.create_account("admin@example.test", "correct-horse", "admin");
    const auto token = store.login("admin@example.test", "correct-horse");

    HERMES_REQUIRE(!token.access_token.empty());
    HERMES_REQUIRE_EQ(token.user.email, "admin@example.test");
    HERMES_REQUIRE_EQ(token.user.role, "admin");
    const auto authenticated = store.authenticate(token.access_token);
    HERMES_REQUIRE_EQ(authenticated.id, token.user.id);
    HERMES_REQUIRE_EQ(authenticated.role, "admin");
    store.revoke(token.access_token);
    bool rejected = false;
    try {
        static_cast<void>(store.authenticate(token.access_token));
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    HERMES_REQUIRE(rejected);
}

HERMES_TEST(account_store_does_not_return_account_existence_on_login) {
    TemporaryDatabase database;
    hermes::AccountStore store(database.path());
    store.create_account("user@example.test", "correct-horse", "user");
    bool wrong_password_rejected = false;
    bool unknown_email_rejected = false;
    try {
        static_cast<void>(store.login("user@example.test", "wrong-password"));
    } catch (const std::invalid_argument& error) {
        wrong_password_rejected = std::string(error.what()).find("invalid credentials") !=
                                  std::string::npos;
    }
    try {
        static_cast<void>(store.login("unknown@example.test", "wrong-password"));
    } catch (const std::invalid_argument& error) {
        unknown_email_rejected = std::string(error.what()).find("invalid credentials") !=
                                 std::string::npos;
    }
    HERMES_REQUIRE(wrong_password_rejected);
    HERMES_REQUIRE(unknown_email_rejected);
}

HERMES_TEST(account_store_only_allows_admin_to_create_accounts) {
    TemporaryDatabase database;
    hermes::AccountStore store(database.path());
    store.create_account("user@example.test", "correct-horse", "user");
    const auto token = store.login("user@example.test", "correct-horse");
    const auto user = store.authenticate(token.access_token);
    bool rejected = false;
    try {
        store.create_account_as(user, "other@example.test", "password-here");
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    HERMES_REQUIRE(rejected);
}

HERMES_TEST(account_store_power_users_can_only_create_regular_users) {
    TemporaryDatabase database;
    hermes::AccountStore store(database.path());
    const auto admin =
        store.create_account("admin@example.test", "administrator-password", "admin");
    const auto power_user = store.create_account_as(
        admin, "power@example.test", "power-user-password", "Power User",
        "power_user");
    HERMES_REQUIRE_EQ(power_user.role, "power_user");

    const auto created_user = store.create_account_as(
        power_user, "created@example.test", "created-user-password");
    HERMES_REQUIRE_EQ(created_user.role, "user");

    bool elevated_creation_rejected = false;
    try {
        static_cast<void>(store.create_account_as(
            power_user, "another-power@example.test", "power-user-password",
            "Another Power User", "power_user"));
    } catch (const std::invalid_argument&) {
        elevated_creation_rejected = true;
    }
    HERMES_REQUIRE(elevated_creation_rejected);

    const auto regular_user =
        store.create_account("regular@example.test", "regular-user-password", "user");
    bool regular_creation_rejected = false;
    try {
        static_cast<void>(store.create_account_as(
            regular_user, "other@example.test", "another-user-password"));
    } catch (const std::invalid_argument&) {
        regular_creation_rejected = true;
    }
    HERMES_REQUIRE(regular_creation_rejected);
}

HERMES_TEST(account_store_migrates_legacy_role_schema_and_preserves_tokens) {
    TemporaryDatabase database;
    sqlite3* legacy = nullptr;
    HERMES_REQUIRE_EQ(sqlite3_open(database.path().string().c_str(), &legacy),
                      SQLITE_OK);
    char* error = nullptr;
    const int result = sqlite3_exec(
        legacy,
        "PRAGMA foreign_keys=ON;"
        "CREATE TABLE accounts("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "email TEXT NOT NULL COLLATE NOCASE UNIQUE,"
        "display_name TEXT NOT NULL DEFAULT '',"
        "role TEXT NOT NULL CHECK(role IN ('admin','user')),"
        "password_salt TEXT NOT NULL DEFAULT '',"
        "password_hash TEXT NOT NULL DEFAULT '',"
        "disabled INTEGER NOT NULL DEFAULT 0 CHECK(disabled IN (0,1)),"
        "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP);"
        "CREATE TABLE user_settings("
        "id INTEGER PRIMARY KEY,"
        "account_id INTEGER NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,"
        "category TEXT NOT NULL,"
        "data TEXT NOT NULL);"
        "CREATE TABLE api_tokens("
        "token_hash TEXT PRIMARY KEY,"
        "account_id INTEGER NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,"
        "expires_at INTEGER NOT NULL,"
        "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP);"
        "INSERT INTO accounts(id,email,display_name,role) "
        "VALUES(1,'legacy@example.test','Legacy Admin','admin');"
        "INSERT INTO api_tokens(token_hash,account_id,expires_at) "
        "VALUES('legacy-hash',1,9999999999);"
        "INSERT INTO user_settings(id,account_id,category,data) "
        "VALUES(1,1,'skills','{}');",
        nullptr, nullptr, &error);
    const std::string migration_setup_error = error == nullptr ? "" : error;
    sqlite3_free(error);
    sqlite3_close(legacy);
    HERMES_REQUIRE_EQ(result, SQLITE_OK);
    HERMES_REQUIRE(migration_setup_error.empty());

    hermes::AccountStore migrated(database.path());
    const auto accounts = migrated.list_accounts();
    HERMES_REQUIRE_EQ(accounts.size(), 1U);
    HERMES_REQUIRE_EQ(accounts.front().email, "legacy@example.test");
    HERMES_REQUIRE_EQ(accounts.front().role, "admin");
    const auto power_user = migrated.create_account(
        "new-power@example.test", "power-user-password", "power_user");
    HERMES_REQUIRE_EQ(power_user.role, "power_user");

    sqlite3* verified = nullptr;
    HERMES_REQUIRE_EQ(sqlite3_open(database.path().string().c_str(), &verified),
                      SQLITE_OK);
    sqlite3_stmt* check = nullptr;
    HERMES_REQUIRE_EQ(sqlite3_prepare_v2(
                          verified,
                          "SELECT (SELECT COUNT(*) FROM pragma_foreign_key_check),"
                          "(SELECT COUNT(*) FROM api_tokens),"
                          "(SELECT COUNT(*) FROM user_settings)",
                          -1, &check, nullptr),
                      SQLITE_OK);
    HERMES_REQUIRE_EQ(sqlite3_step(check), SQLITE_ROW);
    HERMES_REQUIRE_EQ(sqlite3_column_int(check, 0), 0);
    HERMES_REQUIRE_EQ(sqlite3_column_int(check, 1), 1);
    HERMES_REQUIRE_EQ(sqlite3_column_int(check, 2), 1);
    HERMES_REQUIRE_EQ(sqlite3_step(check), SQLITE_DONE);
    sqlite3_finalize(check);
    HERMES_REQUIRE_EQ(sqlite3_close(verified), SQLITE_OK);
}

HERMES_TEST(account_store_rejects_short_password) {
    TemporaryDatabase database;
    hermes::AccountStore store(database.path());
    bool password_rejected = false;
    try {
        store.create_account("user@example.test", "short", "user");
    } catch (const std::invalid_argument&) {
        password_rejected = true;
    }
    HERMES_REQUIRE(password_rejected);
}

HERMES_TEST(account_store_disables_tokens_and_protects_last_admin) {
    TemporaryDatabase database;
    hermes::AccountStore store(database.path());
    const auto admin = store.create_account(
        "admin@example.test", "administrator-password", "admin");
    const auto user = store.create_account(
        "user@example.test", "user-account-password", "user");
    const auto token = store.login("user@example.test", "user-account-password");

    store.set_account_disabled(user.id, true);
    const auto accounts = store.list_accounts();
    HERMES_REQUIRE_EQ(accounts.size(), 2U);
    HERMES_REQUIRE(accounts[1].disabled);
    bool disabled_token_rejected = false;
    try {
        static_cast<void>(store.authenticate(token.access_token));
    } catch (const std::invalid_argument&) {
        disabled_token_rejected = true;
    }
    HERMES_REQUIRE(disabled_token_rejected);

    store.set_account_disabled(user.id, false);
    const auto reenabled = store.login("user@example.test", "user-account-password");
    HERMES_REQUIRE_EQ(store.authenticate(reenabled.access_token).id, user.id);
    store.delete_account(user.id);
    HERMES_REQUIRE_EQ(store.list_accounts().size(), 1U);

    bool last_admin_disable_rejected = false;
    try {
        store.set_account_disabled(admin.id, true);
    } catch (const std::invalid_argument&) {
        last_admin_disable_rejected = true;
    }
    HERMES_REQUIRE(last_admin_disable_rejected);
    bool last_admin_delete_rejected = false;
    try {
        store.delete_account(admin.id);
    } catch (const std::invalid_argument&) {
        last_admin_delete_rejected = true;
    }
    HERMES_REQUIRE(last_admin_delete_rejected);
}
