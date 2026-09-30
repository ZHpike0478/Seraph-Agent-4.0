#include "hermes/session_store.hpp"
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
                ("hermes-test-" + std::to_string(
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

} // namespace

HERMES_TEST(session_store_persists_turns_and_isolates_sessions) {
    TemporaryDatabase database;
    {
        hermes::SessionStore store(database.path());
        store.append_message("alpha", "user", "My name is Ada.");
        store.append_message("alpha", "assistant", "Hello, Ada.");
        store.append_message("beta", "user", "Another conversation.");
    }

    hermes::SessionStore reopened(database.path());
    const auto alpha = reopened.load("alpha");
    const auto beta = reopened.load("beta");

    HERMES_REQUIRE_EQ(alpha.size(), 2U);
    HERMES_REQUIRE_EQ(alpha[0].role, "user");
    HERMES_REQUIRE_EQ(alpha[0].content, "My name is Ada.");
    HERMES_REQUIRE_EQ(alpha[1].content, "Hello, Ada.");
    HERMES_REQUIRE_EQ(beta.size(), 1U);
    HERMES_REQUIRE_EQ(beta[0].content, "Another conversation.");
}

HERMES_TEST(session_store_rejects_empty_session_ids) {
    TemporaryDatabase database;
    hermes::SessionStore store(database.path());
    bool failed = false;

    try {
        store.append_message("", "user", "hello");
    } catch (const std::invalid_argument&) {
        failed = true;
    }

    HERMES_REQUIRE(failed);
}

HERMES_TEST(session_store_tracks_models_and_lists_sessions) {
    TemporaryDatabase database;
    hermes::SessionStore store(database.path());
    store.ensure_session("alpha", "model-a");
    store.append_turn("alpha", "question", "answer");
    store.ensure_session("beta", "model-b");
    store.set_model("alpha", "model-c");

    const auto sessions = store.list_sessions();

    HERMES_REQUIRE_EQ(sessions.size(), 2U);
    HERMES_REQUIRE_EQ(sessions[0].session_id, "alpha");
    HERMES_REQUIRE_EQ(sessions[0].model, "model-c");
    HERMES_REQUIRE_EQ(sessions[0].message_count, 2);
    HERMES_REQUIRE_EQ(sessions[1].session_id, "beta");
    HERMES_REQUIRE_EQ(sessions[1].model, "model-b");
    HERMES_REQUIRE_EQ(sessions[1].message_count, 0);
    HERMES_REQUIRE(store.session_exists("beta"));
    HERMES_REQUIRE(!store.session_exists("missing"));
}

HERMES_TEST(session_store_preserves_existing_model_on_resume) {
    TemporaryDatabase database;
    hermes::SessionStore store(database.path());
    store.ensure_session("alpha", "model-a");
    store.set_model("alpha", "model-b");
    store.ensure_session("alpha", "model-c");

    HERMES_REQUIRE_EQ(store.model_for("alpha"), "model-b");
}

HERMES_TEST(session_store_migrates_existing_message_only_sessions) {
    TemporaryDatabase database;
    sqlite3* legacy_database = nullptr;
    HERMES_REQUIRE_EQ(sqlite3_open(database.path().string().c_str(), &legacy_database),
                      SQLITE_OK);
    char* error = nullptr;
    const int result = sqlite3_exec(
        legacy_database,
        "CREATE TABLE messages ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "session_id TEXT NOT NULL,"
        "role TEXT NOT NULL,"
        "content TEXT NOT NULL,"
        "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP"
        ");"
        "INSERT INTO messages(session_id, role, content) "
        "VALUES('legacy', 'user', 'older message');",
        nullptr, nullptr, &error);
    const std::string error_message = error == nullptr ? "" : error;
    sqlite3_free(error);
    sqlite3_close(legacy_database);
    HERMES_REQUIRE(result == SQLITE_OK);
    HERMES_REQUIRE(error_message.empty());

    hermes::SessionStore store(database.path());
    const auto sessions = store.list_sessions();
    const auto history = store.load("legacy");

    HERMES_REQUIRE(store.session_exists("legacy"));
    HERMES_REQUIRE_EQ(sessions.size(), 1U);
    HERMES_REQUIRE_EQ(sessions[0].message_count, 1);
    HERMES_REQUIRE_EQ(history.size(), 1U);
    HERMES_REQUIRE_EQ(history[0].content, "older message");
    store.ensure_session("legacy", "default-model");
    HERMES_REQUIRE_EQ(store.model_for("legacy"), "default-model");
}

HERMES_TEST(session_store_deletes_only_matching_account_prefix) {
    TemporaryDatabase database;
    hermes::SessionStore store(database.path());
    store.append_turn("account-12-chat", "private prompt", "private reply");
    store.append_turn("account-123-chat", "other prompt", "other reply");
    store.append_turn("default", "unscoped prompt", "unscoped reply");

    store.delete_sessions_with_prefix("account-12-");

    HERMES_REQUIRE(!store.session_exists("account-12-chat"));
    HERMES_REQUIRE(store.session_exists("account-123-chat"));
    HERMES_REQUIRE(store.session_exists("default"));
    HERMES_REQUIRE(store.load("account-12-chat").empty());
    HERMES_REQUIRE_EQ(store.load("account-123-chat").size(), 2U);
}
