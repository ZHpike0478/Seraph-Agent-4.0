#include "hermes/activity_audit_store.hpp"
#include "test_support.hpp"

#include <sqlite3.h>

#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <string>

namespace {

class TemporaryDatabase {
public:
    TemporaryDatabase() {
        path_ = std::filesystem::temp_directory_path() /
                ("seraph-audit-test-" + std::to_string(
                    std::chrono::steady_clock::now().time_since_epoch().count()) +
                 ".db");
        sqlite3* database = nullptr;
        const int result = sqlite3_open(path_.string().c_str(), &database);
        if (result != SQLITE_OK) {
            const std::string message =
                database == nullptr ? "unable to open temporary database"
                                    : sqlite3_errmsg(database);
            if (database != nullptr) {
                sqlite3_close(database);
            }
            throw std::runtime_error(message);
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

HERMES_TEST(activity_audit_store_persists_request_metadata_without_payloads) {
    TemporaryDatabase database;
    {
        hermes::ActivityAuditStore store(database.path());
        const std::int64_t first = store.append(
            hermes::ActivityAuditEvent{
                1, "admin@example.test", "GET", "/v1/settings/theme", 200,
                "127.0.0.1", 8});
        static_cast<void>(store.append(hermes::ActivityAuditEvent{
            2, "user@example.test", "POST", "/v1/chat", 502, "127.0.0.2", 125}));

        const auto page = store.list(10);
        HERMES_REQUIRE_EQ(page.events.size(), 2U);
        HERMES_REQUIRE_EQ(page.events[0].path, "/v1/chat");
        HERMES_REQUIRE_EQ(page.events[0].actor_email, "user@example.test");
        HERMES_REQUIRE_EQ(page.events[0].status, 502);
        HERMES_REQUIRE_EQ(page.events[0].duration_ms, 125);
        HERMES_REQUIRE_EQ(page.events[1].id, first);
    }

    hermes::ActivityAuditStore reopened(database.path());
    const auto page = reopened.list(10);
    HERMES_REQUIRE_EQ(page.events.size(), 2U);
    HERMES_REQUIRE_EQ(page.events[1].path, "/v1/settings/theme");
}

HERMES_TEST(activity_audit_store_pages_newest_first_without_gaps) {
    TemporaryDatabase database;
    hermes::ActivityAuditStore store(database.path());
    for (int index = 0; index < 5; ++index) {
        static_cast<void>(store.append(hermes::ActivityAuditEvent{
            1, "admin@example.test", "GET", "/v1/health", 200,
            "127.0.0.1", index}));
    }

    const auto first = store.list(2);
    const auto second = store.list(2, first.next_cursor);
    const auto third = store.list(2, second.next_cursor);

    HERMES_REQUIRE_EQ(first.events.size(), 2U);
    HERMES_REQUIRE_EQ(second.events.size(), 2U);
    HERMES_REQUIRE_EQ(third.events.size(), 1U);
    HERMES_REQUIRE(first.events[0].id > first.events[1].id);
    HERMES_REQUIRE(first.events[1].id > second.events[0].id);
    HERMES_REQUIRE(second.events[1].id > third.events[0].id);
    HERMES_REQUIRE_EQ(third.next_cursor, 0);
}

HERMES_TEST(activity_audit_store_reads_oldest_unreported_events_without_gaps) {
    TemporaryDatabase database;
    hermes::ActivityAuditStore store(database.path());
    for (int index = 0; index < 5; ++index) {
        static_cast<void>(store.append(hermes::ActivityAuditEvent{
            1, "admin@example.test", "GET", "/v1/health", 200,
            "127.0.0.1", index}));
    }

    const auto first = store.list_after(0, 2);
    const auto second = store.list_after(first.back().id, 2);
    const auto third = store.list_after(second.back().id, 2);

    HERMES_REQUIRE_EQ(first.size(), 2U);
    HERMES_REQUIRE_EQ(second.size(), 2U);
    HERMES_REQUIRE_EQ(third.size(), 1U);
    HERMES_REQUIRE(first.front().id < first.back().id);
    HERMES_REQUIRE(first.back().id < second.front().id);
    HERMES_REQUIRE(second.back().id < third.front().id);
    HERMES_REQUIRE_EQ(store.latest_id(), third.front().id);
}

HERMES_TEST(activity_audit_store_rejects_invalid_records_and_page_limits) {
    TemporaryDatabase database;
    hermes::ActivityAuditStore store(database.path());
    bool invalid_event = false;
    bool invalid_limit = false;

    try {
        static_cast<void>(store.append(hermes::ActivityAuditEvent{
            -1, "", "GET", "/v1/health", 200, "127.0.0.1", 1}));
    } catch (const std::invalid_argument&) {
        invalid_event = true;
    }
    try {
        static_cast<void>(store.list(101));
    } catch (const std::invalid_argument&) {
        invalid_limit = true;
    }

    HERMES_REQUIRE(invalid_event);
    HERMES_REQUIRE(invalid_limit);
    HERMES_REQUIRE(store.list(100).events.empty());
}
