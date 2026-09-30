#pragma once

#include <cstdint>
#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

struct sqlite3;

namespace hermes {

struct ActivityAuditEvent {
    std::int64_t actor_account_id;
    std::string actor_email;
    std::string method;
    std::string path;
    int status;
    std::string client_ip;
    std::int64_t duration_ms;
};

struct ActivityAuditRecord : ActivityAuditEvent {
    std::int64_t id;
    std::int64_t occurred_at;
};

struct ActivityAuditRecordPage {
    std::vector<ActivityAuditRecord> events;
    std::int64_t next_cursor;
};

class ActivityAuditStore {
public:
    explicit ActivityAuditStore(const std::filesystem::path& path);
    ~ActivityAuditStore();

    ActivityAuditStore(const ActivityAuditStore&) = delete;
    ActivityAuditStore& operator=(const ActivityAuditStore&) = delete;

    [[nodiscard]] std::int64_t append(const ActivityAuditEvent& event);
    [[nodiscard]] ActivityAuditRecordPage list(
        std::size_t limit, std::int64_t before_id = 0) const;
    [[nodiscard]] std::vector<ActivityAuditRecord> list_after(
        std::int64_t after_id, std::size_t limit) const;
    [[nodiscard]] std::int64_t latest_id() const;

private:
    sqlite3* database_{nullptr};
};

} // namespace hermes
