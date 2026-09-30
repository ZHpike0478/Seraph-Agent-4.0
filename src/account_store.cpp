#include "hermes/account_store.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace hermes {
namespace {

constexpr int kPasswordRounds = 600000;
constexpr int kSaltBytes = 16;
constexpr int kHashBytes = 32;
constexpr std::int64_t kTokenLifetimeSeconds = 86400;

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
        check_sqlite(database_, sqlite3_prepare_v2(database_, sql, -1, &statement_, nullptr),
                     "prepare account query");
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

std::string hex_encode(const unsigned char* bytes, std::size_t size) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result(size * 2U, '0');
    for (std::size_t index = 0; index < size; ++index) {
        result[index * 2U] = digits[bytes[index] >> 4U];
        result[index * 2U + 1U] = digits[bytes[index] & 0x0fU];
    }
    return result;
}

std::string random_hex(std::size_t byte_count) {
    std::vector<unsigned char> bytes(byte_count);
    if (byte_count > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        RAND_bytes(bytes.data(), static_cast<int>(byte_count)) != 1) {
        throw std::runtime_error("generate secure random bytes");
    }
    return hex_encode(bytes.data(), bytes.size());
}

void bind_text(sqlite3* database, sqlite3_stmt* statement, int index,
               std::string_view value) {
    if (value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw std::length_error("account field exceeds the supported size");
    }
    check_sqlite(database,
                 sqlite3_bind_text(statement, index,
                                   value.empty() ? "" : value.data(),
                                   static_cast<int>(value.size()), SQLITE_TRANSIENT),
                 "bind account field");
}

UserAccount read_account(sqlite3_stmt* statement, bool includes_disabled = false) {
    const auto* email = sqlite3_column_text(statement, 1);
    const auto* display_name = sqlite3_column_text(statement, 2);
    const auto* role = sqlite3_column_text(statement, 3);
    return UserAccount{
        sqlite3_column_int64(statement, 0),
        email == nullptr ? "" : reinterpret_cast<const char*>(email),
        display_name == nullptr ? "" : reinterpret_cast<const char*>(display_name),
        role == nullptr ? "" : reinterpret_cast<const char*>(role),
        includes_disabled && sqlite3_column_int(statement, 4) != 0};
}

std::int64_t unix_time_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace

AccountStore::AccountStore(const std::filesystem::path& path) {
    const std::string native_path = path.string();
    const int result = sqlite3_open_v2(
        native_path.c_str(), &database_,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (result != SQLITE_OK) {
        const std::string error =
            database_ == nullptr ? "unable to open SQLite database"
                                 : sqlite3_errmsg(database_);
        if (database_ != nullptr) {
            sqlite3_close(database_);
            database_ = nullptr;
        }
        throw std::runtime_error("open account database: " + error);
    }
    sqlite3_busy_timeout(database_, 5000);
    check_sqlite(database_, sqlite3_extended_result_codes(database_, 1),
                 "enable SQLite extended errors");
    initialize_schema();
}

AccountStore::~AccountStore() {
    if (database_ != nullptr) {
        sqlite3_close(database_);
    }
}

void AccountStore::initialize_schema() {
    char* error = nullptr;
    const int result = sqlite3_exec(
        database_,
        "PRAGMA foreign_keys=ON;"
        "CREATE TABLE IF NOT EXISTS accounts ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "email TEXT NOT NULL COLLATE NOCASE UNIQUE,"
        "display_name TEXT NOT NULL DEFAULT '',"
        "role TEXT NOT NULL CHECK(role IN ('admin','power_user','user')),"
        "password_salt TEXT NOT NULL DEFAULT '',"
        "password_hash TEXT NOT NULL DEFAULT '',"
        "disabled INTEGER NOT NULL DEFAULT 0 CHECK(disabled IN (0,1)),"
        "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP"
        ");"
        "CREATE TABLE IF NOT EXISTS api_tokens ("
        "token_hash TEXT PRIMARY KEY,"
        "account_id INTEGER NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,"
        "expires_at INTEGER NOT NULL,"
        "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP"
        ");",
        nullptr, nullptr, &error);
    if (result != SQLITE_OK) {
        const std::string message = error == nullptr ? sqlite3_errmsg(database_) : error;
        sqlite3_free(error);
        throw std::runtime_error("initialize account store: " + message);
    }
    std::string schema_sql;
    {
        Statement schema(database_,
                         "SELECT sql FROM sqlite_master "
                         "WHERE type='table' AND name='accounts'");
        const int schema_result = sqlite3_step(schema.get());
        if (schema_result != SQLITE_ROW) {
            throw std::runtime_error("read account schema: " +
                                     std::string(sqlite3_errmsg(database_)));
        }
        const auto* schema_text = sqlite3_column_text(schema.get(), 0);
        schema_sql =
            schema_text == nullptr ? "" : reinterpret_cast<const char*>(schema_text);
    }
    if (schema_sql.find("'power_user'") != std::string::npos) {
        return;
    }

    check_sqlite(database_,
                 sqlite3_exec(database_, "PRAGMA foreign_keys=OFF", nullptr,
                              nullptr, nullptr),
                 "disable foreign keys for account role migration");
    char* migration_error = nullptr;
    const int migration_result = sqlite3_exec(
        database_,
        "BEGIN IMMEDIATE;"
        "CREATE TABLE accounts_replacement ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "email TEXT NOT NULL COLLATE NOCASE UNIQUE,"
        "display_name TEXT NOT NULL DEFAULT '',"
        "role TEXT NOT NULL CHECK(role IN ('admin','power_user','user')),"
        "password_salt TEXT NOT NULL DEFAULT '',"
        "password_hash TEXT NOT NULL DEFAULT '',"
        "disabled INTEGER NOT NULL DEFAULT 0 CHECK(disabled IN (0,1)),"
        "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP"
        ");"
        "INSERT INTO accounts_replacement("
        "id,email,display_name,role,password_salt,password_hash,disabled,created_at"
        ") SELECT id,email,display_name,role,password_salt,password_hash,disabled,"
        "created_at FROM accounts;"
        "DROP TABLE accounts;"
        "ALTER TABLE accounts_replacement RENAME TO accounts;"
        "COMMIT;",
        nullptr, nullptr, &migration_error);
    if (migration_result != SQLITE_OK) {
        const std::string message =
            migration_error == nullptr ? sqlite3_errmsg(database_) : migration_error;
        sqlite3_free(migration_error);
        sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr);
        sqlite3_exec(database_, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr);
        throw std::runtime_error("migrate account roles: " + message);
    }
    check_sqlite(database_,
                 sqlite3_exec(database_, "PRAGMA foreign_keys=ON", nullptr,
                              nullptr, nullptr),
                 "enable foreign keys after account role migration");
}

void AccountStore::validate_account_input(std::string_view email,
                                          std::string_view password,
                                          std::string_view role) const {
    const std::size_t at = email.find('@');
    if (email.size() < 6U || email.size() > 254U || at == 0U ||
        at == std::string_view::npos || at + 3U >= email.size() ||
        email.find('@', at + 1U) != std::string_view::npos ||
        email.substr(at + 1U).find('.') == std::string_view::npos ||
        email.find_first_of(" \r\n\t") != std::string_view::npos) {
        throw std::invalid_argument("a valid email address is required");
    }
    if (!password.empty() && (password.size() < 12U || password.size() > 1024U)) {
        throw std::invalid_argument("password must contain between 12 and 1024 bytes");
    }
    if (role != "admin" && role != "power_user" && role != "user") {
        throw std::invalid_argument("role must be admin, power_user, or user");
    }
}

std::string AccountStore::hash_password(std::string_view password,
                                        std::string_view salt) const {
    if (password.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        salt.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw std::length_error("password exceeds the supported size");
    }
    std::array<unsigned char, kHashBytes> derived{};
    if (PKCS5_PBKDF2_HMAC(
            password.data(), static_cast<int>(password.size()),
            reinterpret_cast<const unsigned char*>(salt.data()),
            static_cast<int>(salt.size()), kPasswordRounds, EVP_sha256(),
            static_cast<int>(derived.size()), derived.data()) != 1) {
        throw std::runtime_error("derive account password hash");
    }
    return hex_encode(derived.data(), derived.size());
}

bool AccountStore::verify_password(std::string_view password, std::string_view salt,
                                   std::string_view expected_hash) const {
    const std::string calculated = hash_password(password, salt);
    return calculated.size() == expected_hash.size() &&
           CRYPTO_memcmp(calculated.data(), expected_hash.data(), calculated.size()) == 0;
}

std::string AccountStore::hash_token(std::string_view token) const {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0;
    if (EVP_Digest(token.data(), token.size(), digest.data(), &digest_size, EVP_sha256(),
                   nullptr) != 1) {
        throw std::runtime_error("hash access token");
    }
    return hex_encode(digest.data(), digest_size);
}

UserAccount AccountStore::create_account(std::string_view email,
                                        std::string_view password,
                                        std::string_view role,
                                        std::string_view display_name) {
    validate_account_input(email, password, role);
    const std::string normalized_email = [&email] {
        std::string value(email);
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        return value;
    }();
    const std::string salt = password.empty() ? "" : random_hex(kSaltBytes);
    const std::string password_hash =
        password.empty() ? "" : hash_password(password, salt);

    Statement insert(
        database_,
        "INSERT INTO accounts(email, display_name, role, password_salt, password_hash) "
        "VALUES(?1, ?2, ?3, ?4, ?5)");
    bind_text(database_, insert.get(), 1, normalized_email);
    bind_text(database_, insert.get(), 2, display_name);
    bind_text(database_, insert.get(), 3, role);
    bind_text(database_, insert.get(), 4, salt);
    bind_text(database_, insert.get(), 5, password_hash);
    const int insert_result = sqlite3_step(insert.get());
    if (insert_result == SQLITE_CONSTRAINT_UNIQUE ||
        insert_result == SQLITE_CONSTRAINT_PRIMARYKEY) {
        throw std::invalid_argument("account already exists");
    }
    check_step(database_, insert_result, "create account");
    return find_by_email(normalized_email);
}

UserAccount AccountStore::create_account_as(const UserAccount& actor,
                                            std::string_view email,
                                            std::string_view password,
                                            std::string_view display_name,
                                            std::string_view role) {
    if (actor.role != "admin" && actor.role != "power_user") {
        throw std::invalid_argument("account creation permission required");
    }
    if (role != "user" && role != "power_user") {
        throw std::invalid_argument("only user or power_user accounts can be created");
    }
    if (actor.role == "power_user" && role != "user") {
        throw std::invalid_argument("power users can only create regular users");
    }
    return create_account(email, password, role, display_name);
}

UserAccount AccountStore::bootstrap_admin(std::string_view email,
                                          std::string_view password) {
    if (account_count() != 0) {
        throw std::invalid_argument("account store is already initialized");
    }
    return create_account(email, password, "admin", "Administrator");
}

std::int64_t AccountStore::account_count() const {
    Statement statement(database_, "SELECT COUNT(*) FROM accounts");
    const int result = sqlite3_step(statement.get());
    if (result != SQLITE_ROW) {
        throw std::runtime_error("count accounts: " +
                                 std::string(sqlite3_errmsg(database_)));
    }
    return sqlite3_column_int64(statement.get(), 0);
}

UserAccount AccountStore::find_by_email(std::string_view email) const {
    Statement statement(
        database_,
        "SELECT id, email, display_name, role FROM accounts "
        "WHERE email = ?1 AND disabled = 0");
    bind_text(database_, statement.get(), 1, email);
    const int result = sqlite3_step(statement.get());
    if (result != SQLITE_ROW) {
        if (result != SQLITE_DONE) {
            throw std::runtime_error("find account: " +
                                     std::string(sqlite3_errmsg(database_)));
        }
        throw std::invalid_argument("account is not provisioned");
    }
    return read_account(statement.get());
}

IssuedToken AccountStore::issue_token(const UserAccount& account) {
    if (account.id <= 0) {
        throw std::invalid_argument("account must be persisted before token issuance");
    }
    const std::string token = random_hex(32U);
    const std::string token_hash = hash_token(token);
    const std::int64_t expires = unix_time_now() + kTokenLifetimeSeconds;
    Statement insert(
        database_,
        "INSERT INTO api_tokens(token_hash, account_id, expires_at) VALUES(?1, ?2, ?3)");
    bind_text(database_, insert.get(), 1, token_hash);
    check_sqlite(database_,
                 sqlite3_bind_int64(insert.get(), 2, account.id),
                 "bind token account");
    check_sqlite(database_, sqlite3_bind_int64(insert.get(), 3, expires),
                 "bind token expiry");
    check_step(database_, sqlite3_step(insert.get()), "issue access token");
    return IssuedToken{token, account, expires};
}

IssuedToken AccountStore::login(std::string_view email, std::string_view password) {
    if (password.empty() || password.size() > 1024U) {
        throw std::invalid_argument("invalid credentials");
    }
    std::string normalized_email(email);
    std::transform(normalized_email.begin(), normalized_email.end(),
                   normalized_email.begin(), [](unsigned char ch) {
                       return static_cast<char>(std::tolower(ch));
                   });
    Statement statement(
        database_,
        "SELECT id, email, display_name, role, password_salt, password_hash "
        "FROM accounts WHERE email = ?1 AND disabled = 0");
    bind_text(database_, statement.get(), 1, normalized_email);
    const int result = sqlite3_step(statement.get());
    if (result != SQLITE_ROW) {
        if (result != SQLITE_DONE) {
            throw std::runtime_error("read account credentials: " +
                                     std::string(sqlite3_errmsg(database_)));
        }
        static_cast<void>(hash_password(password, "nonexistent-account-salt"));
        throw std::invalid_argument("invalid credentials");
    }

    UserAccount account = read_account(statement.get());
    const auto* salt_text = sqlite3_column_text(statement.get(), 4);
    const int salt_size = sqlite3_column_bytes(statement.get(), 4);
    const auto* hash_text = sqlite3_column_text(statement.get(), 5);
    const int hash_size = sqlite3_column_bytes(statement.get(), 5);
    const std::string salt =
        salt_text == nullptr
            ? ""
            : std::string(reinterpret_cast<const char*>(salt_text),
                          static_cast<std::size_t>(salt_size));
    const std::string expected_hash =
        hash_text == nullptr
            ? ""
            : std::string(reinterpret_cast<const char*>(hash_text),
                          static_cast<std::size_t>(hash_size));
    const bool has_local_password = !salt.empty() && !expected_hash.empty();
    const bool password_matches =
        has_local_password
            ? verify_password(password, salt, expected_hash)
            : (static_cast<void>(hash_password(password, "nonexistent-account-salt")),
               false);
    if (!password_matches) {
        throw std::invalid_argument("invalid credentials");
    }
    return issue_token(account);
}

UserAccount AccountStore::authenticate(std::string_view access_token) {
    if (access_token.size() < 32U || access_token.size() > 128U) {
        throw std::invalid_argument("invalid or expired bearer token");
    }
    Statement statement(
        database_,
        "SELECT accounts.id, accounts.email, accounts.display_name, accounts.role "
        "FROM api_tokens JOIN accounts ON accounts.id = api_tokens.account_id "
        "WHERE api_tokens.token_hash = ?1 AND api_tokens.expires_at > ?2 "
        "AND accounts.disabled = 0");
    bind_text(database_, statement.get(), 1, hash_token(access_token));
    check_sqlite(database_,
                 sqlite3_bind_int64(statement.get(), 2, unix_time_now()),
                 "bind token current time");
    const int result = sqlite3_step(statement.get());
    if (result == SQLITE_ROW) {
        return read_account(statement.get());
    }
    if (result != SQLITE_DONE) {
        throw std::runtime_error("authenticate bearer token: " +
                                 std::string(sqlite3_errmsg(database_)));
    }
    throw std::invalid_argument("invalid or expired bearer token");
}

UserAccount AccountStore::find_verified_oidc_email(std::string_view email) const {
    return find_by_email(email);
}

std::vector<UserAccount> AccountStore::list_accounts() const {
    Statement statement(
        database_,
        "SELECT id, email, display_name, role, disabled FROM accounts ORDER BY id");
    std::vector<UserAccount> accounts;
    for (;;) {
        const int result = sqlite3_step(statement.get());
        if (result == SQLITE_DONE) {
            return accounts;
        }
        if (result != SQLITE_ROW) {
            throw std::runtime_error("list accounts: " +
                                     std::string(sqlite3_errmsg(database_)));
        }
        accounts.push_back(read_account(statement.get(), true));
    }
}

void AccountStore::set_account_disabled(std::int64_t account_id, bool disabled) {
    if (account_id <= 0) {
        throw std::invalid_argument("account ID must be positive");
    }
    check_sqlite(database_,
                 sqlite3_exec(database_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr),
                 "begin account status update");
    try {
        Statement lookup(database_,
                         "SELECT role, disabled FROM accounts WHERE id = ?1");
        check_sqlite(database_, sqlite3_bind_int64(lookup.get(), 1, account_id),
                     "bind account ID");
        const int result = sqlite3_step(lookup.get());
        if (result == SQLITE_DONE) {
            throw std::invalid_argument("account not found");
        }
        if (result != SQLITE_ROW) {
            throw std::runtime_error("read account status: " +
                                     std::string(sqlite3_errmsg(database_)));
        }
        const auto* role_text = sqlite3_column_text(lookup.get(), 0);
        const std::string role =
            role_text == nullptr ? "" : reinterpret_cast<const char*>(role_text);
        const bool currently_disabled = sqlite3_column_int(lookup.get(), 1) != 0;
        if (disabled && !currently_disabled && role == "admin") {
            Statement count(database_,
                            "SELECT COUNT(*) FROM accounts "
                            "WHERE role = 'admin' AND disabled = 0");
            const int count_result = sqlite3_step(count.get());
            if (count_result != SQLITE_ROW) {
                throw std::runtime_error(
                    "count active administrators: " +
                    std::string(sqlite3_errmsg(database_)));
            }
            if (sqlite3_column_int64(count.get(), 0) <= 1) {
                throw std::invalid_argument(
                    "cannot disable the last active administrator");
            }
        }
        Statement update(database_,
                         "UPDATE accounts SET disabled = ?1 WHERE id = ?2");
        check_sqlite(database_,
                     sqlite3_bind_int(update.get(), 1, disabled ? 1 : 0),
                     "bind disabled state");
        check_sqlite(database_, sqlite3_bind_int64(update.get(), 2, account_id),
                     "bind account ID");
        check_step(database_, sqlite3_step(update.get()), "update account status");
        Statement revoke(database_, "DELETE FROM api_tokens WHERE account_id = ?1");
        check_sqlite(database_, sqlite3_bind_int64(revoke.get(), 1, account_id),
                     "bind token account ID");
        check_step(database_, sqlite3_step(revoke.get()), "revoke account tokens");
        check_sqlite(database_,
                     sqlite3_exec(database_, "COMMIT", nullptr, nullptr, nullptr),
                     "commit account status update");
    } catch (...) {
        sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

void AccountStore::delete_account(std::int64_t account_id) {
    if (account_id <= 0) {
        throw std::invalid_argument("account ID must be positive");
    }
    check_sqlite(database_,
                 sqlite3_exec(database_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr),
                 "begin account deletion");
    try {
        Statement lookup(database_,
                         "SELECT role, disabled FROM accounts WHERE id = ?1");
        check_sqlite(database_, sqlite3_bind_int64(lookup.get(), 1, account_id),
                     "bind account ID");
        const int result = sqlite3_step(lookup.get());
        if (result == SQLITE_DONE) {
            throw std::invalid_argument("account not found");
        }
        if (result != SQLITE_ROW) {
            throw std::runtime_error("read account for deletion: " +
                                     std::string(sqlite3_errmsg(database_)));
        }
        const auto* role_text = sqlite3_column_text(lookup.get(), 0);
        const std::string role =
            role_text == nullptr ? "" : reinterpret_cast<const char*>(role_text);
        const bool disabled = sqlite3_column_int(lookup.get(), 1) != 0;
        if (role == "admin" && !disabled) {
            Statement count(database_,
                            "SELECT COUNT(*) FROM accounts "
                            "WHERE role = 'admin' AND disabled = 0");
            const int count_result = sqlite3_step(count.get());
            if (count_result != SQLITE_ROW) {
                throw std::runtime_error(
                    "count active administrators: " +
                    std::string(sqlite3_errmsg(database_)));
            }
            if (sqlite3_column_int64(count.get(), 0) <= 1) {
                throw std::invalid_argument(
                    "cannot delete the last active administrator");
            }
        }
        Statement remove(database_, "DELETE FROM accounts WHERE id = ?1");
        check_sqlite(database_, sqlite3_bind_int64(remove.get(), 1, account_id),
                     "bind account ID");
        check_step(database_, sqlite3_step(remove.get()), "delete account");
        check_sqlite(database_,
                     sqlite3_exec(database_, "COMMIT", nullptr, nullptr, nullptr),
                     "commit account deletion");
    } catch (...) {
        sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

void AccountStore::revoke(std::string_view access_token) {
    Statement statement(database_, "DELETE FROM api_tokens WHERE token_hash = ?1");
    bind_text(database_, statement.get(), 1, hash_token(access_token));
    check_step(database_, sqlite3_step(statement.get()), "revoke access token");
}

} // namespace hermes
