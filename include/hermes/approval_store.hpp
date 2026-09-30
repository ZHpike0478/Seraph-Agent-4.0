#pragma once

#include <filesystem>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

struct sqlite3;

namespace hermes {

struct PendingApproval {
    std::string id;
    std::string tool_name;
    std::string status;
    std::int64_t expires_at;
    nlohmann::json arguments;
};

struct ApprovalClaim {
    std::string id;
    std::string tool_name;
    std::string status;
    nlohmann::json arguments;
};

class ApprovalStore {
public:
    explicit ApprovalStore(const std::filesystem::path& path);
    ~ApprovalStore();

    ApprovalStore(const ApprovalStore&) = delete;
    ApprovalStore& operator=(const ApprovalStore&) = delete;

    [[nodiscard]] PendingApproval create(
        std::int64_t requester_id, std::string_view tool_name,
        const nlohmann::json& arguments, std::int64_t lifetime_seconds = 900);
    [[nodiscard]] std::vector<PendingApproval> list_pending(
        std::int64_t requester_id) const;
    [[nodiscard]] ApprovalClaim begin_decision(
        std::string_view approval_id, std::int64_t requester_id, bool approve);
    void finish(std::string_view approval_id, std::int64_t requester_id,
                std::string_view status);
    [[nodiscard]] std::vector<std::string> audit_events(
        std::string_view approval_id, std::int64_t requester_id) const;

private:
    void initialize_schema();
    sqlite3* database_{nullptr};
    mutable std::mutex mutex_;
};

} // namespace hermes
