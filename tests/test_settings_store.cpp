#include "hermes/settings_store.hpp"
#include "test_support.hpp"

#include <sqlite3.h>

#include <filesystem>
#include <chrono>
#include <stdexcept>
#include <string>

namespace {

class TemporaryDatabase {
public:
    TemporaryDatabase() {
        path_ = std::filesystem::temp_directory_path() /
                ("hermes-settings-test-" + std::to_string(
                    std::chrono::steady_clock::now().time_since_epoch().count()) +
                 ".db");
        sqlite3* database = nullptr;
        const int result = sqlite3_open(path_.string().c_str(), &database);
        if (result != SQLITE_OK) {
            const std::string error = database == nullptr
                                          ? "unable to open temporary database"
                                          : sqlite3_errmsg(database);
            if (database != nullptr) {
                sqlite3_close(database);
            }
            throw std::runtime_error(error);
        }
        char* error = nullptr;
        const int schema_result = sqlite3_exec(
            database,
            "CREATE TABLE accounts(id INTEGER PRIMARY KEY);"
            "INSERT INTO accounts(id) VALUES(1),(2);",
            nullptr, nullptr, &error);
        const std::string message = error == nullptr ? "" : error;
        sqlite3_free(error);
        sqlite3_close(database);
        if (schema_result != SQLITE_OK) {
            throw std::runtime_error(message);
        }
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

HERMES_TEST(settings_store_persists_and_isolates_account_settings) {
    TemporaryDatabase database;
    std::int64_t first_id = 0;
    {
        hermes::SettingsStore store(database.path());
        const auto created = store.create(
            1, "skills",
            nlohmann::json{{"name", "release-notes"},
                           {"instructions", "Summarize changes."},
                           {"enabled", true}});
        first_id = created.id;
        static_cast<void>(store.create(
            2, "skills",
            nlohmann::json{{"name", "private-skill"},
                           {"instructions", "Keep this private."},
                           {"enabled", true}}));
        HERMES_REQUIRE_EQ(store.list(1, "skills").size(), 1U);
        HERMES_REQUIRE_EQ(store.list(2, "skills").size(), 1U);
        HERMES_REQUIRE_EQ(store.list(1, "mcp").size(), 0U);
    }

    hermes::SettingsStore reopened(database.path());
    const auto entries = reopened.list(1, "skills");
    HERMES_REQUIRE_EQ(entries.size(), 1U);
    HERMES_REQUIRE_EQ(entries[0].id, first_id);
    HERMES_REQUIRE_EQ(entries[0].data["name"], "release-notes");
    HERMES_REQUIRE_EQ(reopened.list(2, "skills")[0].data["name"],
                      "private-skill");
}

HERMES_TEST(settings_store_updates_and_deletes_only_owned_records) {
    TemporaryDatabase database;
    hermes::SettingsStore store(database.path());
    const auto entry = store.create(
        1, "providers",
        nlohmann::json{{"name", "Local"}, {"model", "model-a"}});

    HERMES_REQUIRE(!store.update(
        2, "providers", entry.id,
        nlohmann::json{{"name", "Changed"}, {"model", "model-b"}}));
    HERMES_REQUIRE(!store.erase(2, "providers", entry.id));
    HERMES_REQUIRE(store.update(
        1, "providers", entry.id,
        nlohmann::json{{"name", "Local"}, {"model", "model-b"}}));
    HERMES_REQUIRE_EQ(store.list(1, "providers")[0].data["model"], "model-b");
    HERMES_REQUIRE(store.erase(1, "providers", entry.id));
    HERMES_REQUIRE(store.list(1, "providers").empty());
}

HERMES_TEST(settings_store_validates_categories_payloads_and_theme) {
    TemporaryDatabase database;
    bool invalid_category = false;
    bool invalid_payload = false;
    bool invalid_theme = false;

    {
        hermes::SettingsStore store(database.path());
        try {
            static_cast<void>(store.list(1, "unknown"));
        } catch (const std::invalid_argument&) {
            invalid_category = true;
        }
        try {
            static_cast<void>(store.create(1, "skills", nlohmann::json::array()));
        } catch (const std::invalid_argument&) {
            invalid_payload = true;
        }
        try {
            store.set_theme(1, "neon");
        } catch (const std::invalid_argument&) {
            invalid_theme = true;
        }
        HERMES_REQUIRE_EQ(store.theme(1), "system");
        store.set_theme(1, "dark");
    }

    HERMES_REQUIRE(invalid_category);
    HERMES_REQUIRE(invalid_payload);
    HERMES_REQUIRE(invalid_theme);
    hermes::SettingsStore reopened(database.path());
    HERMES_REQUIRE_EQ(reopened.theme(1), "dark");
}
