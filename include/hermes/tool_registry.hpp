#pragma once

#include <nlohmann/json.hpp>

#include <functional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace hermes {

struct ToolPrincipal {
    std::string id;
    std::string role;
    std::set<std::string> permissions;
};

struct ToolDefinition {
    std::string name;
    std::string description;
    std::string required_permission;
    std::vector<std::string> allowed_roles;
    bool requires_approval;
    nlohmann::json input_schema;
};

class ToolAccessDenied final : public std::runtime_error {
public:
    explicit ToolAccessDenied(const std::string& message)
        : std::runtime_error(message) {}
};

class ToolApprovalRequired final : public std::runtime_error {
public:
    explicit ToolApprovalRequired(const std::string& message)
        : std::runtime_error(message) {}
};

class ToolRegistry {
public:
    using Handler = std::function<nlohmann::json(
        const nlohmann::json&, const ToolPrincipal&)>;

    void register_tool(ToolDefinition definition, Handler handler);
    [[nodiscard]] std::vector<ToolDefinition> available_to(
        const ToolPrincipal& principal) const;
    [[nodiscard]] nlohmann::json invoke(
        const std::string& name, const nlohmann::json& arguments,
        const ToolPrincipal& principal, bool approved) const;

private:
    struct RegisteredTool {
        ToolDefinition definition;
        Handler handler;
    };

    [[nodiscard]] static bool can_use(const ToolDefinition& definition,
                                      const ToolPrincipal& principal);
    std::vector<RegisteredTool> tools_;
};

} // namespace hermes
