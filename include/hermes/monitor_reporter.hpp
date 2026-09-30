#pragma once

#include "hermes/activity_audit_store.hpp"
#include "hermes/http_request_client.hpp"

#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <stop_token>
#include <thread>

struct sqlite3;

namespace hermes {

struct MonitorConfiguration {
    std::string endpoint;
    std::string bearer_token;
    std::string instance_id;
    bool enabled;
    std::int64_t last_delivered_event_id;
};

struct MonitorDeliveryStatus {
    bool connected{false};
    std::int64_t last_heartbeat_at{0};
    std::string last_error;
};

class MonitorConfigurationStore {
public:
    explicit MonitorConfigurationStore(const std::filesystem::path& path);
    ~MonitorConfigurationStore();

    MonitorConfigurationStore(const MonitorConfigurationStore&) = delete;
    MonitorConfigurationStore& operator=(const MonitorConfigurationStore&) = delete;

    [[nodiscard]] MonitorConfiguration load() const;
    void configure(std::string_view endpoint, std::string_view bearer_token,
                   bool enabled, std::int64_t initial_event_cursor);
    void acknowledge_events(std::string_view endpoint,
                           std::string_view instance_id,
                           std::int64_t event_id);

private:
    sqlite3* database_{nullptr};
};

class MonitorReporter {
public:
    MonitorReporter(MonitorConfigurationStore& configuration,
                    ActivityAuditStore& audit,
                    IHttpRequestClient& request_client,
                    bool start_worker = true);
    ~MonitorReporter();

    MonitorReporter(const MonitorReporter&) = delete;
    MonitorReporter& operator=(const MonitorReporter&) = delete;

    void start();
    void notify_configuration_changed();
    [[nodiscard]] bool report_once();
    [[nodiscard]] MonitorDeliveryStatus status() const;

private:
    void run(std::stop_token stop_token);
    void set_failure(std::string message);

    MonitorConfigurationStore& configuration_;
    ActivityAuditStore& audit_;
    IHttpRequestClient& request_client_;
    mutable std::mutex status_mutex_;
    std::mutex report_mutex_;
    std::condition_variable_any wake_condition_;
    bool wake_requested_{false};
    MonitorDeliveryStatus status_;
    std::jthread worker_;
};

[[nodiscard]] bool valid_monitor_endpoint(std::string_view endpoint);
[[nodiscard]] bool valid_monitor_bearer_token(std::string_view token);

} // namespace hermes
