#include "hermes/monitor_reporter.hpp"

#include <sqlite3.h>
#include <openssl/rand.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace hermes {
namespace {

using Json = nlohmann::json;

void check_sqlite(sqlite3* database, int result, std::string_view operation) {
    if (result != SQLITE_OK) {
        throw std::runtime_error(std::string(operation) + ": " +
                                 sqlite3_errmsg(database));
    }
}

class Statement {
public:
    Statement(sqlite3* database, const char* sql) : database_(database) {
        check_sqlite(database_,
                     sqlite3_prepare_v2(database_, sql, -1, &statement_, nullptr),
                     "prepare monitor configuration query");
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
    check_sqlite(database,
                 sqlite3_bind_text(statement, index, value.data(),
                                   static_cast<int>(value.size()), SQLITE_TRANSIENT),
                 "bind monitor configuration");
}

std::string column_string(sqlite3_stmt* statement, int index) {
    const auto* value = sqlite3_column_text(statement, index);
    const int size = sqlite3_column_bytes(statement, index);
    if (value == nullptr || size <= 0) {
        return {};
    }
    return std::string(reinterpret_cast<const char*>(value),
                       static_cast<std::size_t>(size));
}

std::string create_instance_id() {
    std::array<unsigned char, 16> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        throw std::runtime_error("generate monitor instance ID");
    }
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2U);
    for (const unsigned char byte : bytes) {
        result.push_back(digits[byte >> 4U]);
        result.push_back(digits[byte & 0x0fU]);
    }
    return result;
}

long current_time_seconds() {
    return static_cast<long>(std::chrono::duration_cast<std::chrono::seconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count());
}

std::string endpoint_path(std::string_view endpoint, std::string_view path) {
    std::string url(endpoint);
    while (!url.empty() && url.back() == '/') {
        url.pop_back();
    }
    url.append(path);
    return url;
}

void require_success(const HttpResult& result, std::string_view operation) {
    if (result.status_code < 200 || result.status_code >= 300) {
        throw std::runtime_error(std::string(operation) +
                                 " returned HTTP status " +
                                 std::to_string(result.status_code));
    }
}

} // namespace

bool valid_monitor_endpoint(std::string_view endpoint) {
    constexpr std::string_view scheme = "https://";
    if (!endpoint.starts_with(scheme) || endpoint.size() > 2048U ||
        endpoint.size() == scheme.size() ||
        endpoint.find_first_of("?#@") != std::string_view::npos) {
        return false;
    }
    const std::size_t authority_end = endpoint.find('/', scheme.size());
    const std::string_view authority = endpoint.substr(
        scheme.size(), authority_end == std::string_view::npos
                           ? endpoint.size() - scheme.size()
                           : authority_end - scheme.size());
    if (authority.empty() || authority.front() == ':' || authority.back() == ':') {
        return false;
    }
    return std::all_of(endpoint.begin(), endpoint.end(), [](unsigned char value) {
        return value > 0x20U && value != 0x7fU;
    });
}

bool valid_monitor_bearer_token(std::string_view token) {
    return token.size() >= 8U && token.size() <= 2048U &&
           std::all_of(token.begin(), token.end(), [](unsigned char value) {
               return value > 0x20U && value <= 0x7eU;
           });
}

MonitorConfigurationStore::MonitorConfigurationStore(
    const std::filesystem::path& path) {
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
        throw std::runtime_error("open monitor configuration database: " + message);
    }
    sqlite3_busy_timeout(database_, 5000);
    char* error = nullptr;
    const int schema_result = sqlite3_exec(
        database_,
        "CREATE TABLE IF NOT EXISTS monitor_configuration ("
        "id INTEGER PRIMARY KEY CHECK(id=1),"
        "endpoint TEXT NOT NULL DEFAULT '',"
        "bearer_token TEXT NOT NULL DEFAULT '',"
        "instance_id TEXT NOT NULL,"
        "enabled INTEGER NOT NULL DEFAULT 0 CHECK(enabled IN (0,1)),"
        "last_delivered_event_id INTEGER NOT NULL DEFAULT 0"
        ");",
        nullptr, nullptr, &error);
    if (schema_result != SQLITE_OK) {
        const std::string message =
            error == nullptr ? sqlite3_errmsg(database_) : error;
        sqlite3_free(error);
        sqlite3_close(database_);
        database_ = nullptr;
        throw std::runtime_error("initialize monitor configuration: " + message);
    }
    Statement insert(database_,
                     "INSERT OR IGNORE INTO monitor_configuration(id, instance_id) "
                     "VALUES(1, ?1)");
    const std::string instance_id = create_instance_id();
    bind_text(database_, insert.get(), 1, instance_id);
    if (sqlite3_step(insert.get()) != SQLITE_DONE) {
        throw std::runtime_error("initialize monitor instance ID: " +
                                 std::string(sqlite3_errmsg(database_)));
    }
}

MonitorConfigurationStore::~MonitorConfigurationStore() {
    if (database_ != nullptr) {
        sqlite3_close(database_);
    }
}

MonitorConfiguration MonitorConfigurationStore::load() const {
    Statement statement(
        database_,
        "SELECT endpoint, bearer_token, instance_id, enabled, "
        "last_delivered_event_id FROM monitor_configuration WHERE id=1");
    const int result = sqlite3_step(statement.get());
    if (result != SQLITE_ROW) {
        throw std::runtime_error("read monitor configuration: " +
                                 std::string(sqlite3_errmsg(database_)));
    }
    return MonitorConfiguration{
        column_string(statement.get(), 0),
        column_string(statement.get(), 1),
        column_string(statement.get(), 2),
        sqlite3_column_int(statement.get(), 3) != 0,
        sqlite3_column_int64(statement.get(), 4)};
}

void MonitorConfigurationStore::configure(
    std::string_view endpoint, std::string_view bearer_token, bool enabled,
    std::int64_t initial_event_cursor) {
    if (!valid_monitor_endpoint(endpoint) || initial_event_cursor < 0) {
        throw std::invalid_argument(
            "monitor endpoint must be a valid HTTPS URL and cursor non-negative");
    }
    const MonitorConfiguration current = load();
    std::string selected_token(bearer_token);
    if (selected_token.empty()) {
        if (current.bearer_token.empty() || current.endpoint != endpoint) {
            throw std::invalid_argument(
                "a bearer token is required for a new monitor endpoint");
        }
        selected_token = current.bearer_token;
    } else if (!valid_monitor_bearer_token(selected_token)) {
        throw std::invalid_argument(
            "monitor bearer token must be 8..2048 visible ASCII characters");
    }

    Statement statement(
        database_,
        "UPDATE monitor_configuration SET endpoint=?1, bearer_token=?2, "
        "enabled=?3, last_delivered_event_id=CASE "
        "WHEN endpoint<>?1 THEN ?4 ELSE last_delivered_event_id END WHERE id=1");
    bind_text(database_, statement.get(), 1, endpoint);
    bind_text(database_, statement.get(), 2, selected_token);
    check_sqlite(database_,
                 sqlite3_bind_int(statement.get(), 3, enabled ? 1 : 0),
                 "bind monitor enabled state");
    check_sqlite(database_,
                 sqlite3_bind_int64(statement.get(), 4, initial_event_cursor),
                 "bind monitor event cursor");
    if (sqlite3_step(statement.get()) != SQLITE_DONE) {
        throw std::runtime_error("save monitor configuration: " +
                                 std::string(sqlite3_errmsg(database_)));
    }
}

void MonitorConfigurationStore::acknowledge_events(
    std::string_view endpoint, std::string_view instance_id,
    std::int64_t event_id) {
    if (event_id <= 0) {
        throw std::invalid_argument("monitor event ID must be positive");
    }
    Statement statement(
        database_,
        "UPDATE monitor_configuration SET last_delivered_event_id="
        "MAX(last_delivered_event_id, ?1) "
        "WHERE id=1 AND endpoint=?2 AND instance_id=?3");
    check_sqlite(database_,
                 sqlite3_bind_int64(statement.get(), 1, event_id),
                 "bind delivered monitor event ID");
    bind_text(database_, statement.get(), 2, endpoint);
    bind_text(database_, statement.get(), 3, instance_id);
    if (sqlite3_step(statement.get()) != SQLITE_DONE) {
        throw std::runtime_error("acknowledge monitor events: " +
                                 std::string(sqlite3_errmsg(database_)));
    }
}

MonitorReporter::MonitorReporter(MonitorConfigurationStore& configuration,
                                 ActivityAuditStore& audit,
                                 IHttpRequestClient& request_client,
                                 bool start_worker)
    : configuration_(configuration), audit_(audit),
      request_client_(request_client) {
    if (start_worker) {
        start();
    }
}

MonitorReporter::~MonitorReporter() {
    if (worker_.joinable()) {
        worker_.request_stop();
        wake_condition_.notify_all();
    }
}

void MonitorReporter::start() {
    if (worker_.joinable()) {
        throw std::logic_error("monitor reporting worker is already running");
    }
    worker_ = std::jthread([this](std::stop_token stop_token) {
        run(stop_token);
    });
}

void MonitorReporter::notify_configuration_changed() {
    {
        std::lock_guard lock(status_mutex_);
        wake_requested_ = true;
    }
    wake_condition_.notify_all();
}

bool MonitorReporter::report_once() {
    std::lock_guard report_lock(report_mutex_);
    const MonitorConfiguration configuration = configuration_.load();
    if (!configuration.enabled) {
        std::lock_guard status_lock(status_mutex_);
        status_.connected = false;
        status_.last_error.clear();
        return false;
    }
    try {
        const Json heartbeat{
            {"protocol_version", 1},
            {"instance_id", configuration.instance_id},
            {"sent_at", current_time_seconds()},
            {"status", "healthy"},
            {"version", "0.1.0"},
            {"latest_audit_event_id", audit_.latest_id()}};
        const std::vector<std::string> headers{
            "Authorization: Bearer " + configuration.bearer_token,
            "Content-Type: application/json",
            "Accept: application/json"};
        const HttpResult heartbeat_result = request_client_.request_with_timeout(
            "POST",
            endpoint_path(configuration.endpoint,
                          "/api/v1/agents/heartbeat"),
            headers, heartbeat.dump(), std::chrono::seconds(5));
        require_success(heartbeat_result, "monitor heartbeat");
        {
            std::lock_guard status_lock(status_mutex_);
            status_.last_heartbeat_at = current_time_seconds();
        }

        const auto events = audit_.list_after(
            configuration.last_delivered_event_id, 50U);
        if (!events.empty()) {
            Json reported_events = Json::array();
            for (const ActivityAuditRecord& event : events) {
                reported_events.push_back(
                    Json{{"event_id", event.id},
                         {"occurred_at", event.occurred_at},
                         {"method", event.method},
                         {"status", event.status},
                         {"duration_ms", event.duration_ms}});
            }
            const Json event_batch{
                {"protocol_version", 1},
                {"instance_id", configuration.instance_id},
                {"events", std::move(reported_events)}};
            const HttpResult event_result = request_client_.request_with_timeout(
                "POST",
                endpoint_path(configuration.endpoint, "/api/v1/agents/events"),
                headers, event_batch.dump(), std::chrono::seconds(5));
            require_success(event_result, "monitor event delivery");
            configuration_.acknowledge_events(
                configuration.endpoint, configuration.instance_id,
                events.back().id);
        }
        std::lock_guard status_lock(status_mutex_);
        status_.connected = true;
        status_.last_error.clear();
        return true;
    } catch (const std::exception& error) {
        set_failure(error.what());
        throw;
    }
}

MonitorDeliveryStatus MonitorReporter::status() const {
    std::lock_guard lock(status_mutex_);
    return status_;
}

void MonitorReporter::run(std::stop_token stop_token) {
    while (!stop_token.stop_requested()) {
        try {
            static_cast<void>(report_once());
        } catch (const std::exception& error) {
            set_failure(error.what());
        }
        std::unique_lock lock(status_mutex_);
        wake_condition_.wait_for(lock, stop_token, std::chrono::seconds(10),
                                 [this] {
                                     const bool requested = wake_requested_;
                                     wake_requested_ = false;
                                     return requested;
                                 });
    }
}

void MonitorReporter::set_failure(std::string message) {
    constexpr std::size_t max_error_size = 256U;
    if (message.size() > max_error_size) {
        message.resize(max_error_size);
    }
    std::lock_guard lock(status_mutex_);
    status_.connected = false;
    status_.last_error = std::move(message);
}

} // namespace hermes
