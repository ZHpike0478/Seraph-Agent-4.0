#include "hermes/tool_registry.hpp"

#include <algorithm>
#include <cctype>
#include <utility>

namespace hermes {

void ToolRegistry::register_tool(ToolDefinition definition, Handler handler) {
    const bool valid_name =
        !definition.name.empty() && definition.name.size() <= 64U &&
        std::all_of(definition.name.begin(), definition.name.end(),
                    [](unsigned char ch) {
                        return std::isalnum(ch) != 0 || ch == '.' || ch == '_' ||
                               ch == '-';
                    });
    if (!valid_name || definition.description.empty() ||
        definition.required_permission.empty() ||
        definition.allowed_roles.empty() || !definition.input_schema.is_object() ||
        !handler) {
        throw std::invalid_argument("tool definition is invalid");
    }
    const auto duplicate = std::find_if(
        tools_.begin(), tools_.end(), [&definition](const RegisteredTool& tool) {
            return tool.definition.name == definition.name;
        });
    if (duplicate != tools_.end()) {
        throw std::invalid_argument("tool name is already registered");
    }
    tools_.push_back(RegisteredTool{std::move(definition), std::move(handler)});
}

bool ToolRegistry::can_use(const ToolDefinition& definition,
                           const ToolPrincipal& principal) {
    const bool role_allowed =
        std::find(definition.allowed_roles.begin(), definition.allowed_roles.end(),
                  principal.role) != definition.allowed_roles.end();
    return role_allowed &&
           principal.permissions.contains(definition.required_permission);
}

std::vector<ToolDefinition> ToolRegistry::available_to(
    const ToolPrincipal& principal) const {
    std::vector<ToolDefinition> available;
    for (const RegisteredTool& tool : tools_) {
        if (can_use(tool.definition, principal)) {
            available.push_back(tool.definition);
        }
    }
    return available;
}

nlohmann::json ToolRegistry::invoke(const std::string& name,
                                    const nlohmann::json& arguments,
                                    const ToolPrincipal& principal,
                                    bool approved) const {
    const auto found = std::find_if(
        tools_.begin(), tools_.end(), [&name](const RegisteredTool& tool) {
            return tool.definition.name == name;
        });
    if (found == tools_.end()) {
        throw std::invalid_argument("unknown tool");
    }
    if (!can_use(found->definition, principal)) {
        throw ToolAccessDenied("tool permission denied");
    }
    if (found->definition.requires_approval && !approved) {
        throw ToolApprovalRequired("explicit approval is required");
    }
    if (!arguments.is_object()) {
        throw std::invalid_argument("tool arguments must be a JSON object");
    }
    return found->handler(arguments, principal);
}

} // namespace hermes
