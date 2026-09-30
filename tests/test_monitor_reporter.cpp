#include "hermes/activity_audit_store.hpp"
#include "hermes/http_request_client.hpp"
#include "hermes/monitor_reporter.hpp"
#include "test_support.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

class TemporaryDatabase {
public:
    TemporaryDatabase() {
        path_ = std::filesystem::temp_directory_path() /
                ("seraph-monitor-test-" + std::to_string(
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
        sqlite3_close(database);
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

struct CapturedRequest {
    std::string method;
    std::string url;
    std::vector<std::string> headers;
    std::string body;
    std::chrono::seconds timeout;
};

class FakeRequestClient final : public hermes::IHttpRequestClient {
public:
    hermes::HttpResult request(std::string_view method, std::string_view url,
                               const std::vector<std::string>& headers,
                               std::string_view body) override {
        return request_with_timeout(method, url, headers, body,
                                    std::chrono::seconds(60));
    }

    hermes::HttpResult request_with_timeout(
        std::string_view method, std::string_view url,
        const std::vector<std::string>& headers, std::string_view body,
        std::chrono::seconds timeout) override {
        requests.push_back(CapturedRequest{std::string(method), std::string(url),
                                           headers, std::string(body), timeout});
        if (status_codes.empty()) {
            return hermes::HttpResult{204, {}};
        }
        const long status = status_codes.front();
        status_codes.erase(status_codes.begin());
        return hermes::HttpResult{status, {}};
    }

    std::vector<CapturedRequest> requests;
    std::vector<long> status_codes;
};

} // namespace

HERMES_TEST(monitor_configuration_persists_credentials_without_exposing_them) {
    TemporaryDatabase database;
    hermes::MonitorConfigurationStore store(database.path());
    store.configure("https://monitor.example.test/seraph", "monitor-secret", true, 7);
    const auto saved = store.load();
    HERMES_REQUIRE(saved.enabled);
    HERMES_REQUIRE_EQ(saved.endpoint, "https://monitor.example.test/seraph");
    HERMES_REQUIRE_EQ(saved.bearer_token, "monitor-secret");
    HERMES_REQUIRE(!saved.instance_id.empty());
    HERMES_REQUIRE_EQ(saved.last_delivered_event_id, 7);

    store.configure("https://monitor.example.test/seraph", "", false, 99);
    const auto disabled = store.load();
    HERMES_REQUIRE(!disabled.enabled);
    HERMES_REQUIRE_EQ(disabled.bearer_token, "monitor-secret");
    HERMES_REQUIRE_EQ(disabled.last_delivered_event_id, 7);
    HERMES_REQUIRE_EQ(disabled.instance_id, saved.instance_id);

    store.configure("https://new-monitor.example.test", "replacement-secret",
                    true, 99);
    store.acknowledge_events(saved.endpoint, saved.instance_id, 120);
    const auto replaced = store.load();
    HERMES_REQUIRE_EQ(replaced.last_delivered_event_id, 99);
    HERMES_REQUIRE_EQ(replaced.endpoint, "https://new-monitor.example.test");
}

HERMES_TEST(monitor_configuration_rejects_untrusted_url_and_header_values) {
    HERMES_REQUIRE(hermes::valid_monitor_endpoint(
        "https://monitor.example.test/seraph"));
    HERMES_REQUIRE(!hermes::valid_monitor_endpoint(
        "http://monitor.example.test/seraph"));
    HERMES_REQUIRE(!hermes::valid_monitor_endpoint(
        "https://user:password@monitor.example.test/seraph"));
    HERMES_REQUIRE(!hermes::valid_monitor_endpoint(
        "https://monitor.example.test/seraph?token=value"));
    HERMES_REQUIRE(hermes::valid_monitor_bearer_token("token-value_123"));
    HERMES_REQUIRE(!hermes::valid_monitor_bearer_token("short"));
    HERMES_REQUIRE(!hermes::valid_monitor_bearer_token("header\r\ninjection"));
}

HERMES_TEST(monitor_reporter_sends_redacted_heartbeat_and_events) {
    TemporaryDatabase database;
    hermes::ActivityAuditStore audit(database.path());
    hermes::MonitorConfigurationStore configuration(database.path());
    configuration.configure("https://monitor.example.test/base", "secret-token",
                             true, 0);
    static_cast<void>(audit.append(hermes::ActivityAuditEvent{
        9, "private.person@example.test", "POST", "/v1/chat", 502,
        "192.0.2.10", 42}));
    FakeRequestClient client;
    hermes::MonitorReporter reporter(configuration, audit, client, false);

    HERMES_REQUIRE(reporter.report_once());

    HERMES_REQUIRE_EQ(client.requests.size(), 2U);
    HERMES_REQUIRE_EQ(client.requests[0].url,
                      "https://monitor.example.test/base/api/v1/agents/heartbeat");
    HERMES_REQUIRE_EQ(client.requests[1].url,
                      "https://monitor.example.test/base/api/v1/agents/events");
    HERMES_REQUIRE_EQ(client.requests[0].method, "POST");
    HERMES_REQUIRE_EQ(client.requests[1].method, "POST");
    HERMES_REQUIRE_EQ(client.requests[0].timeout.count(), 5);
    HERMES_REQUIRE(
        std::find(client.requests[0].headers.begin(),
                  client.requests[0].headers.end(),
                  "Authorization: Bearer secret-token") !=
        client.requests[0].headers.end());
    HERMES_REQUIRE(client.requests[0].body.find("instance_id") != std::string::npos);
    HERMES_REQUIRE(client.requests[1].body.find("\"status\":502") !=
                   std::string::npos);
    HERMES_REQUIRE(client.requests[1].body.find("private.person@example.test") ==
                   std::string::npos);
    HERMES_REQUIRE(client.requests[1].body.find("192.0.2.10") == std::string::npos);
    HERMES_REQUIRE(client.requests[1].body.find("/v1/chat") == std::string::npos);
    HERMES_REQUIRE_EQ(configuration.load().last_delivered_event_id, 1);
    HERMES_REQUIRE(reporter.status().connected);
}

HERMES_TEST(monitor_reporter_retries_events_after_failed_delivery) {
    TemporaryDatabase database;
    hermes::ActivityAuditStore audit(database.path());
    hermes::MonitorConfigurationStore configuration(database.path());
    configuration.configure("https://monitor.example.test", "secret-token", true, 0);
    static_cast<void>(audit.append(hermes::ActivityAuditEvent{
        1, "person@example.test", "GET", "/v1/tools", 200, "127.0.0.1", 5}));
    FakeRequestClient client;
    client.status_codes = {204, 503};
    hermes::MonitorReporter reporter(configuration, audit, client, false);

    bool delivery_failed = false;
    try {
        static_cast<void>(reporter.report_once());
    } catch (const std::runtime_error&) {
        delivery_failed = true;
    }
    HERMES_REQUIRE(delivery_failed);
    HERMES_REQUIRE_EQ(configuration.load().last_delivered_event_id, 0);
    HERMES_REQUIRE(reporter.report_once());
    HERMES_REQUIRE_EQ(configuration.load().last_delivered_event_id, 1);
    HERMES_REQUIRE_EQ(client.requests.size(), 4U);
}
