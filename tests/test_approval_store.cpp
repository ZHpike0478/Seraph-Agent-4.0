#include "hermes/approval_store.hpp"
#include "hermes/account_store.hpp"
#include "test_support.hpp"

#include <chrono>
#include <filesystem>
#include <string>

namespace {

class TemporaryDatabase {
public:
    TemporaryDatabase() {
        path_ = std::filesystem::temp_directory_path() /
                ("hermes-approvals-" +
                 std::to_string(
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

HERMES_TEST(approval_store_binds_approval_to_requester_and_frozen_arguments) {
    TemporaryDatabase database;
    hermes::AccountStore accounts(database.path());
    const auto alice = accounts.create_account(
        "alice@example.test", "alice-password-long", "user");
    const auto bob = accounts.create_account(
        "bob@example.test", "bob-password-long", "user");
    hermes::ApprovalStore store(database.path());
    const auto pending = store.create(
        alice.id, "rag.save_private_document",
        nlohmann::json{{"title", "Pinned title"}, {"text", "Pinned content"}});
    const auto listed = store.list_pending(alice.id);
    HERMES_REQUIRE_EQ(listed.size(), 1U);
    HERMES_REQUIRE_EQ(listed[0].arguments["text"], "Pinned content");
    HERMES_REQUIRE(store.list_pending(bob.id).empty());

    bool cross_account_rejected = false;
    try {
        static_cast<void>(store.begin_decision(pending.id, bob.id, true));
    } catch (const std::invalid_argument&) {
        cross_account_rejected = true;
    }
    HERMES_REQUIRE(cross_account_rejected);

    const auto claim = store.begin_decision(pending.id, alice.id, true);
    HERMES_REQUIRE_EQ(claim.tool_name, "rag.save_private_document");
    HERMES_REQUIRE_EQ(claim.arguments["title"], "Pinned title");
    HERMES_REQUIRE_EQ(claim.arguments["text"], "Pinned content");

    bool replay_rejected = false;
    try {
        static_cast<void>(store.begin_decision(pending.id, alice.id, true));
    } catch (const std::invalid_argument&) {
        replay_rejected = true;
    }
    HERMES_REQUIRE(replay_rejected);

    store.finish(pending.id, alice.id, "executed");
    const auto events = store.audit_events(pending.id, alice.id);
    HERMES_REQUIRE_EQ(events.size(), 3U);
    HERMES_REQUIRE_EQ(events[0], "requested");
    HERMES_REQUIRE_EQ(events[1], "approved");
    HERMES_REQUIRE_EQ(events[2], "executed");
}

HERMES_TEST(approval_store_rejection_is_single_use_and_does_not_return_arguments) {
    TemporaryDatabase database;
    hermes::AccountStore accounts(database.path());
    const auto user = accounts.create_account(
        "user@example.test", "user-password-long", "user");
    hermes::ApprovalStore store(database.path());
    const auto pending = store.create(
        user.id, "rag.save_private_document",
        nlohmann::json{{"title", "No"}, {"text", "Not saved"}});

    const auto claim = store.begin_decision(pending.id, user.id, false);
    HERMES_REQUIRE_EQ(claim.status, "rejected");
    HERMES_REQUIRE(claim.arguments.is_null());
    HERMES_REQUIRE_EQ(store.list_pending(user.id).size(), 0U);
    bool replay_rejected = false;
    try {
        static_cast<void>(store.begin_decision(pending.id, user.id, false));
    } catch (const std::invalid_argument&) {
        replay_rejected = true;
    }
    HERMES_REQUIRE(replay_rejected);
}

HERMES_TEST(approval_store_expires_and_audits_pending_request) {
    TemporaryDatabase database;
    hermes::AccountStore accounts(database.path());
    const auto user = accounts.create_account(
        "user@example.test", "user-password-long", "user");
    hermes::ApprovalStore store(database.path());
    const auto pending = store.create(
        user.id, "rag.save_private_document",
        nlohmann::json{{"title", "Expired"}, {"text", "Expired content"}}, 0);
    HERMES_REQUIRE(store.list_pending(user.id).empty());
    bool expired = false;
    try {
        static_cast<void>(store.begin_decision(pending.id, user.id, true));
    } catch (const std::invalid_argument& error) {
        expired = std::string(error.what()) == "approval expired";
    }
    HERMES_REQUIRE(expired);
    HERMES_REQUIRE_EQ(store.list_pending(user.id).size(), 0U);
    const auto events = store.audit_events(pending.id, user.id);
    HERMES_REQUIRE_EQ(events.size(), 2U);
    HERMES_REQUIRE_EQ(events[1], "expired");
}

HERMES_TEST(approval_store_requires_valid_requests_and_terminal_states) {
    TemporaryDatabase database;
    hermes::AccountStore accounts(database.path());
    const auto user = accounts.create_account(
        "user@example.test", "user-password-long", "user");
    hermes::ApprovalStore store(database.path());
    bool invalid_account_rejected = false;
    try {
        static_cast<void>(store.create(
            0, "rag.save_private_document",
            nlohmann::json{{"title", "x"}, {"text", "y"}}));
    } catch (const std::invalid_argument&) {
        invalid_account_rejected = true;
    }
    HERMES_REQUIRE(invalid_account_rejected);

    const auto pending = store.create(
        user.id, "rag.save_private_document",
        nlohmann::json{{"title", "Pinned"}, {"text", "Body"}});
    static_cast<void>(store.begin_decision(pending.id, user.id, true));
    bool invalid_status_rejected = false;
    try {
        store.finish(pending.id, user.id, "approved");
    } catch (const std::invalid_argument&) {
        invalid_status_rejected = true;
    }
    HERMES_REQUIRE(invalid_status_rejected);
}
