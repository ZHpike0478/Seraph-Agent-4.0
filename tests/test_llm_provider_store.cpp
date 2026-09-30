#include "hermes/llm_provider_store.hpp"
#include "test_support.hpp"

#include <sqlite3.h>

#include <chrono>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>

namespace {

constexpr char kEncryptionKey[] =
    "0123456789abcdef0123456789abcdef"
    "0123456789abcdef0123456789abcdef";

class TemporaryDatabase {
public:
    TemporaryDatabase() {
        path_ = std::filesystem::temp_directory_path() /
                ("seraph-provider-test-" + std::to_string(
                    std::chrono::steady_clock::now().time_since_epoch().count()) +
                 ".db");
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

std::string stored_credential(const std::filesystem::path& path) {
    sqlite3* database = nullptr;
    if (sqlite3_open(path.string().c_str(), &database) != SQLITE_OK) {
        throw std::runtime_error("could not inspect provider test database");
    }
    sqlite3_stmt* statement = nullptr;
    const int prepared = sqlite3_prepare_v2(
        database, "SELECT encrypted_api_key FROM llm_provider_configuration",
        -1, &statement, nullptr);
    if (prepared != SQLITE_OK || sqlite3_step(statement) != SQLITE_ROW) {
        sqlite3_finalize(statement);
        sqlite3_close(database);
        throw std::runtime_error("provider credential was not stored");
    }
    const auto* bytes =
        static_cast<const char*>(sqlite3_column_blob(statement, 0));
    const int length = sqlite3_column_bytes(statement, 0);
    const std::string result(bytes, static_cast<std::size_t>(length));
    sqlite3_finalize(statement);
    sqlite3_close(database);
    return result;
}

} // namespace

HERMES_TEST(llm_provider_store_encrypts_and_persists_credentials) {
    TemporaryDatabase database;
    constexpr std::string_view secret = "test-only-provider-key";
    {
        hermes::LlmProviderStore store(database.path(), kEncryptionKey);
        HERMES_REQUIRE(store.credential_encryption_ready());
        store.configure("Test provider", "https://llm.example.test/v1",
                        "test-model", std::string(secret), false);
        const auto status = store.status();
        HERMES_REQUIRE(status.has_value());
        HERMES_REQUIRE(status->credential_configured);
        HERMES_REQUIRE(status->api_key.empty());
        HERMES_REQUIRE(stored_credential(database.path()).find(secret) ==
                       std::string::npos);
        const auto active = store.active();
        HERMES_REQUIRE(active.has_value());
        HERMES_REQUIRE_EQ(active->api_key, secret);

        store.configure("Updated provider", "https://llm.example.test/v1",
                        "updated-model", std::string{}, false);
        HERMES_REQUIRE_EQ(store.active()->api_key, secret);
    }

    hermes::LlmProviderStore reopened(database.path(), kEncryptionKey);
    HERMES_REQUIRE_EQ(reopened.active()->api_key, secret);
    reopened.clear();
    HERMES_REQUIRE(!reopened.status().has_value());
}

HERMES_TEST(llm_provider_store_requires_encryption_key_for_credentials) {
    TemporaryDatabase database;
    hermes::LlmProviderStore store(database.path(), "");
    HERMES_REQUIRE(!store.credential_encryption_ready());
    bool rejected = false;
    try {
        store.configure("Test provider", "https://llm.example.test/v1",
                        "test-model", std::string("test-only-key"), false);
    } catch (const std::logic_error&) {
        rejected = true;
    }
    HERMES_REQUIRE(rejected);
    HERMES_REQUIRE(!store.status().has_value());
}

HERMES_TEST(llm_provider_store_rejects_malformed_encryption_key) {
    TemporaryDatabase database;
    bool rejected = false;
    try {
        hermes::LlmProviderStore store(database.path(), "not-a-hex-key");
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    HERMES_REQUIRE(rejected);
}
